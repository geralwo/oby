#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "backend/bytecode.h"
#include "compiler/static_ownership.h"
#include "compiler/concurrency.h"
#include "interface/atomic.h"
#include "bytecode/opcode.h"
#include "core/string.h"
#include "util.h"

/* A tagged value occupies one pointer on the stack. */
#define VSLOT ((size_t)sizeof(void *))
#define NO_REG ((size_t)-1)

typedef struct { Type *type; uint32_t id; } DropMapping;

typedef struct {
    Symbol *sym;
    size_t  off;   /* byte offset */
    size_t depth;
    size_t flag;
    bool    in_loop; /* declared inside a loop body: a store may overwrite it
                        every pass, and the slot's old value cannot be told
                        from a dead temporary's, so it is not frame-owned */
} Local;

/* An enclosing loop, for `break`. */
typedef struct {
    int start;       /* the continue target when it is already emitted (while) */
    size_t owned_base; /* scopes outside the loop survive break and continue */
    bool forward;    /* `for`: the continue target (the step) is not emitted yet */
    Array *breaks;   /* positions of `break` jumps, patched at the loop end */
    Array *continues;/* positions of `continue` jumps, patched to the step (for) */
} LoopEntry;

/* One compiled `Function` per function literal: the same literal is reached
   from several places (a method's default is applied by every `{}` literal of
   its type), and its body must compile once â€” a body that constructs the type
   again would otherwise recurse forever. */
typedef struct {
    ASTNode *node;
    Function *fn;
} FnCacheEntry;

/* A bound method value's thunk: `m(receiver, args...)` with the receiver
   captured, one per method. */
typedef struct {
    Symbol   *method;
    Function *fn;
} ThunkEntry;

typedef struct {
    ASTNode *reference_source;
    size_t reference_slot;
    size_t last_instruction;
    size_t spill_count;
    size_t parameter_end;
    DropSchema  *schema;
    Array       *drop_types;
    Sema        *sema;
    Arena       *arena;
    Diagnostics *diag;
    Function    *fn;         /* function currently being compiled */
    Type        *ret_type;   /* declared return type of `fn` */
    size_t       next_off;   /* next free byte offset */
    size_t       frame_size; /* high-water mark, bytes */
    Array       *functions;  /* Array of Function* */
    Array       *locals;     /* Array of Local */
    size_t       locals_base;/* first index of the current function's locals */
    Array       *owned;      /* offsets of active explicitly owned locals */
    size_t       scope_depth;
    size_t       owned_base; /* first owner in the current function */
    Array       *loops;      /* Array of LoopEntry (innermost last) */
    Array       *caps;       /* Array of Symbol*: the current function's upvalues */
    Array       *fn_cache;   /* Array of FnCacheEntry: literal -> compiled function */
    Array       *thunks;     /* Array of ThunkEntry: method -> bound-value thunk */
    /* A member default's expression reads siblings out of the object under
       construction, which is this byte offset (or NO_REG outside one). */
    size_t       default_obj_off;
    /* How many interpolations enclose the one being generated: only a
       top-level one may use the shared scratch builder. */
    int          interp_depth;
    /* True while a value is being evaluated for a consumer that reads it and
       never stores it (a member read, a comparison, a native argument): such a
       value can live in the frame arena. A store, a return, a capture or a
       call to an OBY function clears it. */
    bool         arena_ok;
    CallResultContents own_literal_children; /* consumed by the next expression */
    /* The register a creation was just made into, when that register is a
       local's own (see `own_kind`): `gen_assign` uses it to tell a fresh
       creation from a copy. */
    size_t       made_local;
    /* The binding a function literal is being assigned to, so the compiled
       function carries a name a listing can show (`run`, `vec2i::new`). Set
       by `gen_assign` around the value and consumed by the literal; NULL
       means the literal has no binding and stays `anon`. */
    const char  *fn_name;
} Codegen;

static int backend_native(Codegen *cg, const char *name) {
    int id = native_catalog_find(&cg->sema->natives, name);
    if (id < 0) {
        diag_error(cg->diag, (Token){0}, "bytecode target requires native declaration '%s'", name);
        cg->sema->had_error = true;
    }
    return id;
}


/* Bytes a value of `node`'s type occupies. */
static size_t node_size(ASTNode *node) {
    return type_size(node ? node->type : NULL);
}

/* True if `t` is the contextual keyword `kw`. */
static bool token_is_word(Token t, const char *kw) {
    size_t len = strlen(kw);
    return t.kind == TOKEN_IDENTIFIER && t.length == len && memcmp(t.start, kw, len) == 0;
}

/* The storage kind of a type: tagged (a pointer to an `Obj`) or a packed
   scalar. Packed aggregates (user packed types) are byte-copied, never
   scalars. */
static int kind_of(Type *t) {
    if (!t) return KIND_TAGGED;
    if (type_is_storage_reference(t)) return KIND_UINT64;
    if (t->kind == TYPE_ENUM) return kind_of(t->base);
    if (t->kind != TYPE_PACKED) return KIND_TAGGED;
    if (t->count > 0) return KIND_TAGGED;
    if (t->is_float) return t->size == 8 ? KIND_FLOAT64 : KIND_FLOAT32;
    switch (t->size) {
        case 1:  return KIND_BYTE;
        case 4:  return type_is_unsigned(t) ? KIND_UINT32 : KIND_INT32;
        case 8:  return type_is_unsigned(t) ? KIND_UINT64 : KIND_INT64;
        default: return KIND_TAGGED;   /* user packed types are not scalars */
    }
}

/* The type two operands are evaluated as: the wider of the two. */
static Type *common_type(Type *a, Type *b) {
    if (!a) return b;
    if (!b) return a;
    if (a == b) return a;
    if (kind_of(a) == KIND_TAGGED || kind_of(b) == KIND_TAGGED) return a;
    return type_size(a) >= type_size(b) ? a : b;
}

/* ------------------------------------------------------------------ */
/* Registers (byte offsets)                                           */
/* ------------------------------------------------------------------ */

static size_t reg_alloc(Codegen *cg, size_t size) {
    size_t off = cg->next_off;
    if (size > 65536 || cg->next_off > 65536 - size) {
        if (!cg->sema->had_error) diag_error(cg->diag, (Token){0}, "bytecode function frame exceeds 65536 bytes (function %s, requested %zu + %zu bytes, including temporaries)", cg->fn->name ? cg->fn->name : "?", cg->next_off, size);
        cg->sema->had_error = true;
    }
    if (size > SIZE_MAX - cg->next_off) return 0;
    cg->next_off += size;
    if (cg->next_off > cg->frame_size) cg->frame_size = cg->next_off;
    return off;
}

/* Supported native scalars/aggregates have at most 8-byte natural alignment.
   Both the frame base and the argument block must honor it; aligning fields
   relative to an unaligned register alone is insufficient for C dereferences. */
static size_t native_regs(Codegen *cg, size_t size) {
    size_t aligned = (cg->next_off + 7) & ~(size_t)7;
    if (aligned > cg->next_off) reg_alloc(cg, aligned - cg->next_off);
    cg->fn->align_frame = true;
    return reg_alloc(cg, size);
}

static void release_regs(Codegen *cg, size_t lower, size_t upper);
static void reg_free(Codegen *cg, size_t size) {
    release_regs(cg, cg->next_off - size, cg->next_off);
    cg->next_off -= size;
}

static void emit(Codegen *cg, Instruction ins) {
    cg->last_instruction = cg->fn->code_len;
    function_emit(cg->fn, ins);
    if (cg->fn->code_len != cg->last_instruction + 1) cg->sema->had_error = true;
}
static bool operand(Codegen *cg, size_t value, size_t maximum) {
    if (value <= maximum) return true;
    if (!cg->sema->had_error) diag_error(cg->diag, (Token){0}, "bytecode operand %zu exceeds target range %zu", value, maximum);
    cg->sema->had_error = true; return false;
}
static void emit_n(Codegen *cg, OpCode op, size_t a, size_t b, size_t c, size_t n) {
    size_t count = 0, offset = 0;
    OpCode wide = OP_COUNT;
    switch (op) {
    case OP_SETGLOBAL_TAGGED:
        if (c == DROP_NONE && !n) c = UINT16_MAX;
        if (b > UINT16_MAX || c > UINT16_MAX) { offset = b; count = c; b = c = 0; wide = OP_SETGLOBAL_TAGGED_WIDE; }
        break;
    case OP_MOVEN: case OP_APPEND: case OP_EQPACKED: case OP_NEPACKED:
        if (n > UINT8_MAX) { count = n;
            wide = op == OP_MOVEN ? OP_MOVEN_WIDE : op == OP_APPEND ? OP_APPEND_WIDE : op == OP_EQPACKED ? OP_EQPACKED_WIDE : OP_NEPACKED_WIDE; n = 0; } break;
    case OP_GETFIELD: case OP_LOADREF: case OP_STOREREF:
        if (n > UINT8_MAX || c > UINT16_MAX) { count = n; offset = c; c = n = 0;
            wide = op == OP_GETFIELD ? OP_GETFIELD_WIDE : op == OP_LOADREF ? OP_LOADREF_WIDE : OP_STOREREF_WIDE; } break;
    case OP_SETFIELD:
        if (n > UINT8_MAX || b > UINT16_MAX) { count = n; offset = b; b = n = 0; wide = OP_SETFIELD_WIDE; } break;
    case OP_ADDRFIELD: case OP_PTROFFSET:
        if (c > UINT16_MAX) { offset = c; c = 0; wide = op == OP_ADDRFIELD ? OP_ADDRFIELD_WIDE : OP_PTROFFSET_WIDE; } break;
    case OP_ZERO: case OP_RETURN: case OP_NEWARRAY:
        if (b > UINT16_MAX) { count = b; b = 0; wide = op == OP_ZERO ? OP_ZERO_WIDE : op == OP_RETURN ? OP_RETURN_WIDE : OP_NEWARRAY_WIDE; } break;
    case OP_GETUPVAL:
        if (c > UINT16_MAX) { count = c; c = 0; wide = OP_GETUPVAL_WIDE; } break;
    default: break;
    }
    if (!operand(cg,a,UINT16_MAX) || !operand(cg,b,UINT16_MAX) || !operand(cg,c,UINT16_MAX) ||
        !operand(cg,n,UINT8_MAX) || !operand(cg,count,UINT32_MAX) || !operand(cg,offset,UINT32_MAX)) return;
    emit(cg, INSTR_ABCN(wide == OP_COUNT ? op : wide,a,b,c,n));
    if (wide != OP_COUNT) {
        size_t before = cg->fn->code_len;
        function_emit(cg->fn,WIDE_PAYLOAD(count,offset));
        if (cg->fn->code_len != before + 1) cg->sema->had_error = true;
    }
}
static void emit_abc(Codegen *cg, OpCode op, size_t a, size_t b, size_t c) { emit_n(cg,op,a,b,c,0); }
static void emit_bxn(Codegen *cg, OpCode op, size_t a, size_t bx, size_t n) {
    if (!operand(cg,a,UINT16_MAX) || !operand(cg,bx,UINT32_MAX) || !operand(cg,n,UINT32_MAX)) return;
    if ((op == OP_GETGLOBAL || op == OP_SETGLOBAL) && n > UINT8_MAX) {
        emit(cg, INSTR_ABX(op == OP_GETGLOBAL ? OP_GETGLOBAL_WIDE : OP_SETGLOBAL_WIDE,a,bx));
        size_t before = cg->fn->code_len; function_emit(cg->fn,WIDE_PAYLOAD(n,0));
        if (cg->fn->code_len != before + 1) cg->sema->had_error = true;
    } else if (operand(cg,n,UINT8_MAX)) emit(cg, INSTR_ABXN(op,a,bx,n));
}

/* ------------------------------------------------------------------ */
/* The frame pool                                                     */
/* ------------------------------------------------------------------ */

/* The local whose own register is `off`, or NULL. */
static Local *local_at(Codegen *cg, size_t off) {
    for (size_t i = array_length(cg->locals); i > cg->locals_base; i--) {
        Local *l = (Local *)array_get(cg->locals, i - 1);
        if (l->off == off) return l;
    }
    return NULL;
}

/* How a fresh value's storage is owned: the script's (a local's own register),
   the frame pool's (a heap value the pool reclaims), or the frame arena's (a
   value consumed here and never stored). A creation into a local's register is
   frame-owned too: the frame's end releases it, or the store that overwrites
   it does. A local declared inside a loop is the exception â€” a store may
   overwrite it every pass, and the slot's old value cannot be told from a dead
   temporary's, so it stays script-owned (free it or leak it). */
static bool scoped_ownership(const Symbol *sym) {
    return symbol_has_scoped_ownership(sym);
}

static CallResultContents scoped_contents(const Symbol *sym) {
    (void)sym; return CALL_RESULT_OWN_CONTENTS;
}

static int own_kind(Codegen *cg, size_t dest, Type *t) {
    (void)cg; (void)dest; return type_is_tagged(t) ? OWN_LOCAL : OWN_DURABLE;
}

/* A durable store of a tagged value promotes it: the script owns it now, so
   the pool must not reclaim it. */
static void promote(Codegen *cg, size_t reg, Type *t) {
    (void)cg; (void)reg; (void)t;
}

/* Does `node` contain a call? An interpolation part that calls an OBY function
   can re-enter an interpolation, and the shared scratch builder is not
   reentrant (the inner one resets it), so such a part needs a fresh builder. */
static bool expr_has_call(ASTNode *node) {
    if (!node) return false;
    switch (node->kind) {
        case AST_CALL:
            return true;
        case AST_BINARY_EXPR:
            return expr_has_call(node->as.binary.left) ||
                   expr_has_call(node->as.binary.right);
        case AST_UNARY_EXPR:
            return expr_has_call(node->as.unary.operand);
        case AST_CONDITIONAL_EXPR:
            return expr_has_call(node->as.conditional.cond) ||
                   expr_has_call(node->as.conditional.then_expr) ||
                   expr_has_call(node->as.conditional.else_expr);
        case AST_MEMBER_ACCESS:
            return expr_has_call(node->as.member_access.object);
        case AST_INDEX:
            return expr_has_call(node->as.index.target) ||
                   expr_has_call(node->as.index.index);
        case AST_INTERPOLATED_STRING: {
            Array *parts = node->as.interpolated.parts;
            for (size_t i = 0; i < array_length(parts); i++) {
                if (expr_has_call(*(ASTNode **)array_get(parts, i))) return true;
            }
            return false;
        }
        case AST_ARRAY_LITERAL: {
            Array *elems = node->as.array.elements;
            for (size_t i = 0; i < array_length(elems); i++) {
                if (expr_has_call(*(ASTNode **)array_get(elems, i))) return true;
            }
            return expr_has_call(node->as.array.repeat) ||
                   expr_has_call(node->as.array.count_expr);
        }
        case AST_TABLE_LITERAL: {
            Array *fields = node->as.table.fields;
            for (size_t i = 0; i < array_length(fields); i++) {
                ASTNode *f = *(ASTNode **)array_get(fields, i);
                if (!f) continue;
                if (f->kind == AST_ASSIGN && expr_has_call(f->as.assign.value)) return true;
                if (f->kind == AST_BIND && expr_has_call(f->as.bind.value)) return true;
                if (f->kind == AST_MEMBER_ASSIGN &&
                    expr_has_call(f->as.member_assign.value)) return true;
            }
            return false;
        }
        default:
            return false;
    }
}

/* ------------------------------------------------------------------ */
/* Locals                                                             */
/* ------------------------------------------------------------------ */

static void local_set(Codegen *cg, Symbol *sym, size_t off) {
    Local l = { sym, off, cg->scope_depth, NO_REG, array_length(cg->loops) > 0 };
    array_push(cg->locals, &l);
}

static size_t local_get(Codegen *cg, Symbol *sym) {
    /* Only the current function's locals are visible: an enclosing function's
       locals are below `locals_base`, so a nested body resolves them as
       upvalues instead of reading a same-offset slot. */
    for (size_t i = array_length(cg->locals); i > cg->locals_base; i--) {
        Local *l = (Local *)array_get(cg->locals, i - 1);
        if (l->sym == sym) return l->off;
    }
    return NO_REG;
}

#include "bytecode_ownership.inc"

/* ------------------------------------------------------------------ */
/* Forward declarations                                               */
/* ------------------------------------------------------------------ */

static void gen_stmt(Codegen *cg, ASTNode *node);
static void gen_expr_to(Codegen *cg, ASTNode *node, size_t dest);
static Function *gen_function(Codegen *cg, ASTNode *func, const char *name);
static Function *native_thunk(Codegen *cg, Symbol *symbol);
static void gen_assign(Codegen *cg, Symbol *sym, Type *owner, ASTNode *value);
static void remember_owner(Codegen *cg, Symbol *sym);
static void drop_owned(Codegen *cg, size_t base);

/* Evaluate `node` into `dest` as a value of type `want`, converting between
   packed kinds when the expression's own type has a different width. */
static void gen_address(Codegen *cg, ASTNode *node, size_t dest);
static void gen_chain_address(Codegen *cg, Array *syms, size_t count, size_t dest);

static void gen_expr_as(Codegen *cg, ASTNode *node, size_t dest, Type *want) {
    if (node && type_is_storage_reference(node->type) && want == node->type->referent) {
        size_t pointer = reg_alloc(cg, VSLOT);
        gen_expr_to(cg, node, pointer);
        emit_n(cg, OP_LOADREF, dest, pointer, 0, type_size(want));
        reg_free(cg, VSLOT);
        return;
    }
    int wk = kind_of(want);
    int nk = kind_of(node ? node->type : NULL);
    if (nk == wk || nk == KIND_TAGGED || wk == KIND_TAGGED) {
        gen_expr_to(cg, node, dest);
        return;
    }
    size_t tmp = reg_alloc(cg, node_size(node));
    gen_expr_to(cg, node, tmp);
    emit_n(cg, OP_CONV, dest, tmp, nk, wk);
    reg_free(cg, node_size(node));
}

/* Evaluate `node` into `dest` for a consumer that reads the value and never
   stores it (`arena_ok`), or one that may store it. */
static void gen_expr_owned(Codegen *cg, ASTNode *node, size_t dest, bool arena_ok) {
    bool saved = cg->arena_ok;
    cg->arena_ok = false;
    (void)arena_ok;
    gen_expr_to(cg, node, dest);
    cg->arena_ok = saved;
}

static void gen_expr_as_owned(Codegen *cg, ASTNode *node, size_t dest, Type *want,
                              bool arena_ok) {
    bool saved = cg->arena_ok;
    cg->arena_ok = false;
    (void)arena_ok;
    gen_expr_as(cg, node, dest, want);
    cg->arena_ok = saved;
}



/* Retain a proven fresh initializer under the aggregate. Existing references
   keep their established lifetime and may still be stored in the same value. */
static CallResultContents gen_aggregate_input(Codegen *cg, ASTNode *value, size_t child,
                                              Type *type, CallResultContents own_children) {
    (void)own_children;
    gen_expr_as_owned(cg, value, child, type, false);
    return type_owns_value(type) ? CALL_RESULT_OWN_CONTENTS : CALL_RESULT_DEFAULT;
}

static void gen_slot_adoption(Codegen *cg, ASTNode *value, Type *stored_type, size_t parent, size_t child,
                              size_t slot, AdoptKind kind, CallResultContents adopt) {
    (void)kind;
    if (!adopt) return;
    Instruction previous = cg->fn->code[cg->last_instruction];
    OpCode operation = OP_GET(previous);
    if (operation == OP_SETFIELD || operation == OP_SETFIELD_WIDE || operation == OP_SETINDEX)
        emit_abc(cg, OP_STORE_DROP, parent, slot <= UINT16_MAX ? slot : 0, drop_type(cg, stored_type));
    handoff(cg, value, child);
}

/* The register already holding `node`'s value as `want`, or `NO_REG` when the
   operand must be materialized (a constant, a global, a field, a call, an
   upvalue). A borrowed register is the value's own storage: the caller must
   not `reg_free` it, and must not write it before the instruction that reads
   it.

   Only a bare local read qualifies. A packed member of a local would too
   (`gen_chain_loc` returns it with `is_temp` false), but that is a later step.

   Borrowing is safe because `reg_alloc` hands out offsets at or above
   `next_off` and a local's register is allocated below it and never freed, so
   a temporary can never alias a borrowed local; and the VM's arithmetic
   handlers read both operands before writing the destination, so `dest` may
   alias either operand. */
static size_t operand_reg(Codegen *cg, ASTNode *node, Type *want) {
    if (!node || node->kind != AST_PATH) return NO_REG;
    Array *syms = node->sema.syms;
    if (!syms || array_length(syms) != 1) return NO_REG;
    Symbol *sym = *(Symbol **)array_get(syms, 0);
    if (!sym || sym->kind == SYM_TYPE || sym->is_global || sym->has_const)
        return NO_REG;
    /* The same condition `gen_expr_as` uses to skip a conversion: a kind that
       matches, or a tagged value on either side. */
    int wk = kind_of(want);
    int nk = kind_of(sym->type);
    if (!(nk == wk || nk == KIND_TAGGED || wk == KIND_TAGGED)) return NO_REG;
    return local_get(cg, sym);
}

/* ------------------------------------------------------------------ */
/* Loads                                                              */
/* ------------------------------------------------------------------ */

/* The upvalue slot of `sym` in the function being compiled, or -1. */
static int cap_index(Codegen *cg, Symbol *sym) {
    if (!cg->caps || !sym) return -1;
    for (size_t i = 0; i < array_length(cg->caps); i++) {
        if (*(Symbol **)array_get(cg->caps, i) == sym) return (int)i;
    }
    return -1;
}

static void gen_symbol_to(Codegen *cg, Symbol *sym, size_t dest) {
    if (!sym) { emit_abc(cg, OP_LOADNIL, dest, 0, 0); return; }
    if (sym->native_id >= 0) {
        Function *thunk = native_thunk(cg, sym);
        int k = function_add_const(cg->fn, const_func(thunk));
        emit_bxn(cg, OP_LOADK, dest, k, 0);
        return;
    }
    if (sym->has_const) {
        int k = function_add_const(cg->fn, const_int((int64_t)sym->const_value));
        emit_bxn(cg, OP_LOADK, dest, k, kind_of(sym->type));
        return;
    }
    if (sym->kind == SYM_MEMBER && sym->is_method && !sym->is_global && sym->init &&
        sym->init->kind == AST_FUNC_LITERAL) {
        Function *fn = gen_function(cg, sym->init, sym->name);
        int k = function_add_const(cg->fn, const_func(fn));
        emit_bxn(cg, OP_LOADK, dest, k, 0);
        return;
    }
    if (sym->is_global) {
        /* Workers initialize only immutable, concrete function dependencies.
           Every other global load remains unproved at runtime admission. */
        ASTNode path = {.kind = AST_PATH, .sym = sym};
        ASTNode *target = concurrency_callable_implementation(cg->sema, &path);
        if (cg->fn->concurrency.checked && target && !array_length(target->sema.upvalues)) {
            Function *owner = cg->fn;
            Function *dependency = gen_function(cg, target, sym->name);
            size_t count = owner->concurrency.global_count;
            bool present = false;
            for (size_t i = 0; i < count; i++)
                if (owner->concurrency.globals[i].offset == (size_t)sym->slot) present = true;
            if (!present) {
                FunctionDependency *globals = realloc(owner->concurrency.globals, (count + 1) * sizeof *globals);
                if (!globals) {
                    diag_error(cg->diag, (Token){0}, "out of memory retaining worker dependencies");
                    cg->sema->had_error = true;
                } else {
                    owner->concurrency.globals = globals;
                    globals[count] = (FunctionDependency){sym->slot, dependency};
                    owner->concurrency.global_count++;
                }
            }
        }
        emit_bxn(cg, OP_GETGLOBAL, dest, sym->slot, type_size(sym->type));
    } else {
        size_t r = local_get(cg, sym);
        if (r != NO_REG) {
            if (r != dest)
                emit_n(cg, OP_MOVEN, dest, r, 0, type_size(sym->type));
        } else {
            /* A local of an enclosing function: read it from the closure. */
            int idx = cap_index(cg, sym);
            if (idx >= 0)
                emit_abc(cg, OP_GETUPVAL, dest, idx, type_size(sym->type));
        }
    }
}

/* Evaluate the first `count` segments of a path and return the byte offset of
   the resulting value. `*is_temp` is set when that offset is a scratch copy
   (a global, or a tagged member) rather than the value's own storage; the
   caller must restore `cg->next_off` afterwards. Packed member access is pure
   offset arithmetic on the parent's storage. */
static void gen_reference_member_address(Codegen *cg, size_t pointer, Type *type,
                                         Symbol *member, size_t dest) {
    while (type->referent && type_is_storage_reference(type->referent)) {
        size_t next = reg_alloc(cg, VSLOT);
        emit_n(cg, OP_LOADREF, next, pointer, 0, VSLOT);
        pointer = next; type = type->referent;
    }
    Type *pointee = type->referent;
    if (pointee && pointee->referent) {
        size_t object = reg_alloc(cg, VSLOT);
        emit_n(cg, OP_LOADREF, object, pointer, 0, VSLOT);
        emit_abc(cg, OP_ADDRFIELD, dest, object, member->slot);
    } else emit_abc(cg, OP_PTROFFSET, dest, pointer,
                    type_packed_member_offset(pointee, member));
}

static size_t gen_chain_loc(Codegen *cg, Array *syms, size_t count,
                            Type **out_type, bool *is_temp) {
    Symbol *first = *(Symbol **)array_get(syms, 0);
    Type *cur_type = first->type;

    if (count == 1) {
        if (first->kind != SYM_TYPE && !first->is_global && !first->has_const) {
            size_t off = local_get(cg, first);
            if (off != NO_REG) {
                if (out_type) *out_type = cur_type;
                if (is_temp) *is_temp = false;
                return off;
            }
        }
        /* A member read with no receiver has one only in a member default:
           the object under construction. Its fields are already laid out, so
           the read is a field load. (A packed type's body holds index aliases,
           not defaults, so the object here is never packed.) */
        if (first->kind == SYM_MEMBER && !first->is_global &&
            cg->default_obj_off != NO_REG) {
            size_t off = reg_alloc(cg, type_size(cur_type));
            emit_n(cg, OP_GETFIELD, off, cg->default_obj_off, first->slot,
                                type_size(cur_type));
            if (out_type) *out_type = cur_type;
            if (is_temp) *is_temp = true;
            return off;
        }
        size_t off = reg_alloc(cg, type_size(cur_type));
        gen_symbol_to(cg, first, off);
        if (out_type) *out_type = cur_type;
        if (is_temp) *is_temp = true;
        return off;
    }

    Symbol *m = *(Symbol **)array_get(syms, count - 1);

    /* A static member (`value::name`, where `value` is an object rather than a
       type) lives in global storage, not inside the parent value. */
    if (m->is_global || m->is_static || m->has_const) {
        size_t next = reg_alloc(cg, type_size(m->type));
        gen_symbol_to(cg, m, next);
        if (out_type) *out_type = m->type;
        if (is_temp) *is_temp = true;
        return next;
    }

    bool parent_temp = false;
    Type *parent_type = NULL;
    size_t off = gen_chain_loc(cg, syms, count - 1, &parent_type, &parent_temp);

    if (type_is_storage_reference(parent_type)) {
        Type *pt = parent_type;
        while (pt->referent && type_is_storage_reference(pt->referent)) {
            size_t pointer = reg_alloc(cg, VSLOT);
            emit_n(cg, OP_LOADREF, pointer, off, 0, VSLOT);
            off = pointer; pt = pt->referent;
        }
        Type *pointee = pt->referent;
        size_t next = reg_alloc(cg, type_size(m->type));
        if (pointee && pointee->referent) {
            size_t object = reg_alloc(cg, VSLOT);
            emit_n(cg, OP_LOADREF, object, off, 0, VSLOT);
            emit_n(cg, OP_GETFIELD, next, object, m->slot, type_size(m->type));
        } else if (pointee && pointee->kind == TYPE_PACKED) {
            emit_n(cg, OP_LOADREF, next, off,
                type_packed_member_offset(pointee, m), type_size(m->type));
        }
        if (out_type) *out_type = m->type;
        if (is_temp) *is_temp = true;
        return next;
    }

    if (parent_type && parent_type->kind == TYPE_PACKED && parent_type->count > 0) {
        off += type_packed_member_offset(parent_type, m);
        if (out_type) *out_type = m->type;
        if (is_temp) *is_temp = parent_temp;
        return off;
    }

    size_t next = reg_alloc(cg, type_size(m->type));
    emit_n(cg, OP_GETFIELD, next, off, m->slot, type_size(m->type));
    if (out_type) *out_type = m->type;
    if (is_temp) *is_temp = true;
    return next;
}

/* Store `size` bytes from `src` into the lvalue denoted by the first `count`
   segments of a path. Locals are written in place; globals and object members
   are read-modify-written, recursing when a packed parent is itself a copy. */
static void gen_chain_store(Codegen *cg, Array *syms, size_t count,
                            size_t src, size_t size) {
    Symbol *first = *(Symbol **)array_get(syms, 0);

    if (count == 1) {
        if (first->is_global) {
            promote(cg, src, first->type);
            emit_bxn(cg, OP_SETGLOBAL, src, first->slot, size);
        } else {
            size_t off = local_get(cg, first);
            if (off != NO_REG && off != src)
                emit_n(cg, OP_MOVEN, off, src, 0, size);
        }
        return;
    }

    size_t saved = cg->next_off;
    Type *pt = NULL;
    bool ptemp = false;
    size_t parent = gen_chain_loc(cg, syms, count - 1, &pt, &ptemp);
    Symbol *m = *(Symbol **)array_get(syms, count - 1);

    if (type_is_storage_reference(pt)) {
        size_t pointer = reg_alloc(cg, VSLOT);
        gen_chain_address(cg, syms, count, pointer);
        emit_n(cg, OP_STOREREF, pointer, src, 0, size);
    } else if (pt && pt->kind == TYPE_PACKED && pt->count > 0) {
        size_t moff = type_packed_member_offset(pt, m);
        emit_n(cg, OP_MOVEN, parent + moff, src, 0, size);
        if (ptemp) gen_chain_store(cg, syms, count - 1, parent, type_size(pt));
    } else {
        promote(cg, src, m->type);
        emit_n(cg, OP_SETFIELD, parent, m->slot, src, type_size(m->type));
    }
    release_regs(cg, saved, cg->next_off);
    cg->next_off = saved;
}

/* Evaluate `node` into a stack location and return its byte offset. The caller
   must restore `cg->next_off` afterwards. */
static size_t gen_expr_loc(Codegen *cg, ASTNode *node, Type **out_type, bool *is_temp) {
    if (node && node->kind == AST_PATH && node->sema.syms &&
        array_length(node->sema.syms) > 0) {
        Symbol *first = *(Symbol **)array_get(node->sema.syms, 0);
        if (first->kind != SYM_TYPE)
            return gen_chain_loc(cg, node->sema.syms,
                                 array_length(node->sema.syms), out_type, is_temp);
    }
    size_t off = reg_alloc(cg, node_size(node));
    gen_expr_to(cg, node, off);
    if (out_type) *out_type = node ? node->type : NULL;
    if (is_temp) *is_temp = true;
    return off;
}

/* Store `size` bytes from `src` at `off` bytes into the packed value denoted
   by `base`, writing the modified value back when `base` is a copy. */
static void gen_packed_sub_store(Codegen *cg, ASTNode *base, size_t off,
                                 size_t src, size_t size) {
    size_t saved = cg->next_off;
    if (base->kind == AST_UNARY_EXPR && base->as.unary.op.kind == TOKEN_STAR) {
        size_t pointer = reg_alloc(cg, VSLOT);
        gen_expr_to(cg, base->as.unary.operand, pointer);
        emit_n(cg, OP_STOREREF, pointer, src, off, size);
        release_regs(cg, saved, cg->next_off);
        cg->next_off = saved;
        return;
    }
    Type *bt = NULL;
    bool temp = false;
    size_t loc = gen_expr_loc(cg, base, &bt, &temp);
    emit_n(cg, OP_MOVEN, loc + off, src, 0, size);
    if (temp) {
        if (base->kind == AST_PATH && base->sema.syms) {
            gen_chain_store(cg, base->sema.syms, array_length(base->sema.syms),
                            loc, type_size(bt));
        } else if (base->kind == AST_MEMBER_ACCESS && base->sym) {
            ASTNode *parent = base->as.member_access.object;
            Type *pt = parent ? parent->type : NULL;
            if (pt && pt->kind == TYPE_PACKED && pt->count > 0) {
                gen_packed_sub_store(cg, parent,
                    type_packed_member_offset(pt, base->sym), loc, type_size(bt));
            } else {
                size_t obj = reg_alloc(cg, VSLOT);
                gen_expr_to(cg, parent, obj);
                emit_n(cg, OP_SETFIELD, obj, base->sym->slot, loc,
                                    type_size(bt));
            }
        } else if (base->kind == AST_INDEX && bt && bt->kind == TYPE_PACKED &&
                   bt->count > 0) {
            /* A packed array element: write the modified copy back. */
            ASTNode *arr_node = base->as.index.target;
            Type *at = arr_node ? arr_node->type : NULL;
            if (at && at->kind == TYPE_ARRAY) {
                size_t arr = reg_alloc(cg, VSLOT);
                gen_expr_to(cg, arr_node, arr);
                size_t idx = reg_alloc(cg, type_size(cg->sema->types.int_type));
                gen_expr_as(cg, base->as.index.index, idx, cg->sema->types.int_type);
                emit_abc(cg, OP_SETINDEX, arr, idx, loc);
            } else if (at && at->kind == TYPE_PACKED && at->count > 0) {
                gen_packed_sub_store(cg, arr_node,
                    type_packed_offset(at, (size_t)base->sema.const_index), loc, type_size(bt));
            }
        }
    }
    release_regs(cg, saved, cg->next_off);
    cg->next_off = saved;
}

/* Padding is not a value: native results may contain arbitrary padding bytes.
   Keep the existing byte comparison for leaf values, excluding struct padding. */
static void gen_packed_equal(Codegen *cg, Type *type, size_t dest, size_t left, size_t right) {
    if (!type_packed_has_padding(type)) {
        emit_n(cg, OP_EQPACKED, dest, left, right, type_size(type));
        return;
    }
    Type *first = type_packed_element(type, 0);
    size_t offset = type_packed_offset(type, 0);
    gen_packed_equal(cg, first, dest, left + offset, right + offset);
    size_t scratch = reg_alloc(cg, sizeof(int32_t));
    for (size_t i = 1; i < type->count; i++) {
        Type *field = type_packed_element(type, i);
        offset = type_packed_offset(type, i);
        gen_packed_equal(cg, field, scratch, left + offset, right + offset);
        emit_n(cg, OP_BAND, dest, dest, scratch, KIND_INT32);
    }
    reg_free(cg, sizeof(int32_t));
}

static size_t aligned_local(Codegen *cg, Type *type) {
    size_t align = type_align(type);
    size_t aligned = (cg->next_off + align - 1) & ~(align - 1);
    if (aligned > cg->next_off) reg_alloc(cg, aligned - cg->next_off);
    cg->fn->align_frame = true;
    return reg_alloc(cg, type_size(type));
}

static void gen_chain_address(Codegen *cg, Array *syms, size_t count, size_t dest) {
    Symbol *member = *(Symbol **)array_get(syms, count - 1);
    if (count == 1 || member->is_global) {
        if (member->is_global) emit(cg, INSTR_ABX(OP_ADDRGLOBAL, dest, member->slot));
        else {
            size_t local = local_get(cg, member);
            if (local != NO_REG) {
                cg->fn->align_frame = true;
                emit_abc(cg, OP_ADDRLOCAL, dest, local, 0);
            } else {
                int capture = cap_index(cg, member);
                if (capture >= 0) emit_abc(cg, OP_ADDRUPVAL, dest, capture, 0);
                else if (cg->default_obj_off != NO_REG)
                    emit_abc(cg, OP_ADDRFIELD, dest, cg->default_obj_off, member->slot);
            }
        }
        return;
    }
    Type *pt = NULL;
    bool temp = false;
    size_t parent = gen_chain_loc(cg, syms, count - 1, &pt, &temp);
    if (type_is_storage_reference(pt)) {
        gen_reference_member_address(cg, parent, pt, member, dest);
    } else if (pt && pt->kind == TYPE_PACKED) {
        gen_chain_address(cg, syms, count - 1, dest);
        emit_abc(cg, OP_PTROFFSET, dest, dest, type_packed_member_offset(pt, member));
    } else emit_abc(cg, OP_ADDRFIELD, dest, parent, member->slot);
}

static void gen_address(Codegen *cg, ASTNode *node, size_t dest) {
    size_t saved = cg->next_off;
    if (node->kind == AST_UNARY_EXPR && node->as.unary.op.kind == TOKEN_STAR) {
        gen_expr_to(cg, node->as.unary.operand, dest);
    } else if (!node->type->referent && type_is_tagged(node->type)) {
        gen_expr_to(cg, node, dest); /* alias the existing heap object identity */
    } else if (node->kind == AST_PATH) {
        gen_chain_address(cg, node->sema.syms, array_length(node->sema.syms), dest);
    } else if (node->kind == AST_INDEX) {
        ASTNode *base = node->as.index.target;
        if (base->type->kind == TYPE_PACKED) {
            gen_address(cg, base, dest);
            emit_abc(cg, OP_PTROFFSET, dest, dest,
                type_packed_offset(base->type, (size_t)node->sema.const_index));
        } else {
            size_t array = reg_alloc(cg, VSLOT);
            size_t index = reg_alloc(cg, sizeof(int32_t));
            gen_expr_to(cg, base, array);
            gen_expr_as(cg, node->as.index.index, index, cg->sema->types.int_type);
            emit_abc(cg, OP_ADDRINDEX, dest, array, index);
        }
    } else if (node->kind == AST_MEMBER_ACCESS) {
        ASTNode *base = node->as.member_access.object;
        size_t parent = reg_alloc(cg, VSLOT);
        if (type_is_storage_reference(base->type)) {
            gen_expr_to(cg, base, parent);
            gen_reference_member_address(cg, parent, base->type, node->sym, dest);
        } else if (base->type->kind == TYPE_PACKED) {
            gen_address(cg, base, parent);
            emit_abc(cg, OP_PTROFFSET, dest, parent,
                type_packed_member_offset(base->type, node->sym));
        } else {
            gen_expr_to(cg, base, parent);
            emit_abc(cg, OP_ADDRFIELD, dest, parent, node->sym->slot);
        }
    }
    release_regs(cg, saved, cg->next_off);
    cg->next_off = saved;
}

/* A thunk for a bound method value: `m(receiver, args...)` with the receiver
   captured as upvalue 0. One per method, cached â€” the same method read from
   two receivers shares it.

   The thunk's own parameters are the method's minus the receiver, laid out at
   R[0..] by the calling convention; the call block sits *above* them (the
   callee, the receiver, then the arguments), so the copy cannot overwrite a
   parameter it has not read yet. */
/* Taking a native function as a value needs an ordinary bytecode callable.
   Direct calls keep their existing CALLNATIVE fast path. */
static Function *native_thunk(Codegen *cg, Symbol *symbol) {
    for (size_t i = 0; i < array_length(cg->thunks); i++) {
        ThunkEntry *entry = array_get(cg->thunks, i);
        if (entry->method == symbol) return entry->fn;
    }
    Type *type = symbol->type;
    Function *fn = function_new(symbol->name);
    fn->schema = cg->schema;
    fn->result_bytes = type_size(type->ret);
    fn->result_drop = drop_type(cg, type->ret);
    fn->align_frame = true;
    fn->param_count = (int)type->param_count;
    size_t input_size = 0;
    for (size_t i = 0; i < type->param_count; i++) input_size += type_size(type->params[i]);
    fn->parameter_bytes = input_size;
    size_t block = (input_size + 7) & ~(size_t)7;
    Function *saved_fn = cg->fn;
    cg->fn = fn;
    size_t input = 0, offset = 0, max_align = 1;
    for (size_t i = 0; i < type->param_count; i++) {
        size_t align = type_align(type->params[i]), size = type_size(type->params[i]);
        if (align > max_align) max_align = align;
        offset = (offset + align - 1) & ~(align - 1);
        emit_n(cg, OP_MOVEN, block + offset, input, 0, size);
        input += size; offset += size;
    }
    offset = (offset + max_align - 1) & ~(max_align - 1);
    emit_n(cg, OP_CALLNATIVE, block, symbol->native_id, offset, OWN_POOLED);
    emit_n(cg, OP_RETURN, block, type_size(type->ret), 0, type_is_tagged(type->ret) ? 1 : 0);
    fn->frame_size = block + (offset > type_size(type->ret) ? offset : type_size(type->ret));
    cg->fn = saved_fn;
    array_push(cg->functions, &fn);
    ThunkEntry entry = {symbol, fn};
    array_push(cg->thunks, &entry);
    return fn;
}

static Function *bound_thunk(Codegen *cg, Symbol *method) {
    for (size_t i = 0; i < array_length(cg->thunks); i++) {
        ThunkEntry *e = (ThunkEntry *)array_get(cg->thunks, i);
        if (e->method == method) return e->fn;
    }

    Type *mt = method->type;
    Function *mfn = method->native_id >= 0 ? NULL
                      : gen_function(cg, method->init, method->name ? method->name : "method");
    size_t receiver_size = type_size(mt->params[0]);

    Function *fn = function_new(method->name ? method->name : "method");
    fn->schema = cg->schema;
    fn->result_bytes = type_size(mt->ret);
    fn->result_drop = drop_type(cg, mt->ret);
    fn->align_frame = true;
    array_push(cg->functions, &fn);

    /* The receiver is the thunk's one upvalue. `malloc`, not the arena:
       `function_free` releases these with `free`. */
    fn->up_count = 1;
    fn->up_off = (size_t *)malloc(sizeof(size_t));
    fn->up_size = (size_t *)malloc(sizeof(size_t));
    if (!fn->up_off || !fn->up_size) {
        free(fn->up_off);
        free(fn->up_size);
        fn->up_off = NULL;
        fn->up_size = NULL;
        fn->up_count = 0;
        return fn;
    }
    fn->up_off[0] = 0;
    fn->up_size[0] = receiver_size;
    fn->up_total = receiver_size;

    size_t psize = 0;
    for (size_t i = 1; i < mt->param_count; i++) psize += type_size(mt->params[i]);
    fn->param_count = (int)(mt->param_count - 1);
    fn->parameter_bytes = psize;

    size_t block = (psize + 7) & ~(size_t)7;
    Function *saved_fn = cg->fn;
    size_t saved_off = cg->next_off;
    size_t saved_frame = cg->frame_size;
    cg->fn = fn;
    cg->next_off = 0;
    cg->frame_size = 0;

    size_t parameter_offset = 0;
    for (size_t i = 1; i < mt->param_count; i++) {
        parameter_offset += type_size(mt->params[i]);
    }

    bool dynamic_method = method->virtual_slot || (method->is_method && !method->is_global && method->declaring_type &&
        method->declaring_type->kind == TYPE_OBJ && !type_is_runtime_resource(method->declaring_type));
    if (method->native_id >= 0 && !dynamic_method) {
        size_t off = receiver_size, input = 0;
        size_t max_align = type_align(mt->params[0]);
        emit_abc(cg, OP_GETUPVAL, block, 0, receiver_size);
        for (size_t i = 1; i < mt->param_count; i++) {
            size_t align = type_align(mt->params[i]);
            if (align > max_align) max_align = align;
            size_t size = type_size(mt->params[i]);
            off = (off + align - 1) & ~(align - 1);
            emit_n(cg, OP_MOVEN, block + off, input, 0, size);
            off += size;
            input += size;
        }
        off = (off + max_align - 1) & ~(max_align - 1);
        emit_n(cg, OP_CALLNATIVE, block, method->native_id, off, OWN_POOLED);
        fn->frame_size = block + (off > type_size(mt->ret) ? off : type_size(mt->ret));
    } else {
        if (psize) emit_n(cg, OP_MOVEN, block + VSLOT + receiver_size, 0, 0, psize);
        emit_abc(cg, OP_GETUPVAL, block + VSLOT, 0, receiver_size);
        if (dynamic_method) {
            emit_n(cg, OP_GETFIELD, block, block + VSLOT,
                   method->virtual_slot ? method->virtual_slot->slot : method->slot, VSLOT);
        } else {
            int k = function_add_const(fn, const_func(mfn));
            emit(cg, INSTR_ABX(OP_LOADK, block, k));
        }
        emit_n(cg, OP_CALL, block, mt->param_count,
                            CALL_RESULT_DEFAULT,
                            OWN_POOLED);
        fn->frame_size = block + psize + VSLOT + receiver_size;
        if (block + type_size(mt->ret) > fn->frame_size)
            fn->frame_size = block + type_size(mt->ret);
    }
    size_t input_offset = 0;
    for (size_t i = 1; i < mt->param_count; i++) {
        if (type_param_moves(mt, i)) {
            CleanupEntry *entries = realloc(fn->cleanups, (fn->cleanup_count + 1) * sizeof *entries);
            if (entries) {
                fn->cleanups = entries;
                entries[fn->cleanup_count++] = (CleanupEntry){.offset = input_offset,
                    .flag = SIZE_MAX, .begin = 0, .end = fn->code_len - 1,
                    .type = drop_type(cg, mt->params[i]), .parameter = true};
            }
        }
        input_offset += type_size(mt->params[i]);
    }
    emit_n(cg, OP_RETURN, block, type_size(mt->ret), 0,
                        type_is_tagged(mt->ret) ? 1 : 0);

    cg->fn = saved_fn;
    cg->next_off = saved_off;
    cg->frame_size = saved_frame;

    ThunkEntry e = { method, fn };
    array_push(cg->thunks, &e);
    return fn;
}

/* A bound method value: a closure over the receiver, whose body calls the
   method with it. The receiver is the path's prefix, or â€” for a bare member
   name in a type body â€” the object under construction. */
static void gen_bound_method(Codegen *cg, ASTNode *node, size_t dest) {
    size_t saved = cg->next_off;
    size_t recv;
    if (node->kind == AST_MEMBER_ACCESS) {
        recv = reg_alloc(cg, type_size(node->sym->type->params[0]));
        gen_expr_owned(cg, node->as.member_access.object, recv, true);
    } else {
        Array *syms = node->sema.syms;
        size_t n = syms ? array_length(syms) : 0;
        if (n >= 2) {
            Type *rt = NULL;
            bool temp = false;
            recv = gen_chain_loc(cg, syms, n - 1, &rt, &temp);
        } else {
            recv = cg->default_obj_off;   /* the object under construction */
        }
    }
    Function *thunk = bound_thunk(cg, node->sym);
    int k = function_add_const(cg->fn, const_func(thunk));
    emit_n(cg, OP_CLOSURE, dest, k, recv,
                        own_kind(cg, dest, node->type));
    release_regs(cg, saved, cg->next_off);
    cg->next_off = saved;
}

/* Load the value denoted by a path. Static segments select independent storage;
   subsequent instance segments traverse the value loaded from that storage. */
static void gen_path_to(Codegen *cg, ASTNode *node, size_t dest) {
    if (node->sema.construction_receiver) {
        emit_abc(cg, OP_MOVE, dest, cg->default_obj_off, 0);
        return;
    }
    if (node->sema.bound_method) { gen_bound_method(cg, node, dest); return; }
    Array *syms = node->sema.syms;
    size_t n = syms ? array_length(syms) : 0;
    if (n == 0) { emit_abc(cg, OP_LOADNIL, dest, 0, 0); return; }

    Symbol *first = *(Symbol **)array_get(syms, 0);
    Symbol *last = *(Symbol **)array_get(syms, n - 1);

    /* A member read with no receiver has one in a member default: the object
       under construction, whose fields are already laid out (see
       `gen_chain_loc`). */
    if (n == 1 && first->kind == SYM_MEMBER && !first->is_global &&
        cg->default_obj_off != NO_REG) {
        emit_n(cg, OP_GETFIELD, dest, cg->default_obj_off, first->slot,
                            type_size(first->type));
        return;
    }

    /* A path that ends at a static, a constant or an enum item
       (`T::m`, `v::static_fn`, `ns::Enum::ITEM`) names
       storage that is not part of any instance. */
    if (n == 1 || last->has_const || last->is_static) {
        gen_symbol_to(cg, last, dest);
        return;
    }

    size_t saved = cg->next_off;
    Type *t = NULL;
    bool temp = false;
    size_t off = gen_chain_loc(cg, syms, n, &t, &temp);
    if (off != dest) emit_n(cg, OP_MOVEN, dest, off, 0, type_size(t));
    release_regs(cg, saved, cg->next_off);
    cg->next_off = saved;
}

/* ------------------------------------------------------------------ */
/* Jumps                                                              */
/* ------------------------------------------------------------------ */

static int emit_jump(Codegen *cg, OpCode op, int a) {
    emit(cg, INSTR_ABX(op, a, 0));
    return (int)cg->fn->code_len - 1;
}

static void patch_jump(Codegen *cg, int at) {
    int offset = (int)cg->fn->code_len - at - 1;
    cg->fn->code[at] = INSTR_ABX(OP_JMP, 0, (uint32_t)offset);
}

/* Jump past the body unless `cond` holds: TEST skips the jump when the
   condition is true, so the jump is taken when the case does not match.
   `jumps` collects its index for a later patch. */
static void jump_unless(Codegen *cg, size_t cond, int kind, Array *jumps) {
    emit_n(cg, OP_TEST, cond, 0, 0, kind);
    int j = emit_jump(cg, OP_JMP, 0);
    array_push(jumps, &j);
}

/* ------------------------------------------------------------------ */
/* Calls                                                              */
/* ------------------------------------------------------------------ */

/* Array growth intrinsics (`arr.push(x)`, `.pop()`, `.insert(i, x)`,
   `.remove(i)`). Sema rewrote the callee to the receiver and set `builtin`. */
static void gen_array_builtin(Codegen *cg, ASTNode *node, size_t dest) {
    ASTNode *recv = node->as.call.callee;
    Array *args = node->as.call.args;
    size_t argc = array_length(args);
    Type *et = (recv->type && recv->type->kind == TYPE_ARRAY) ? recv->type->base : NULL;
    size_t esize = type_size(et);
    Type *it = cg->sema->types.int_type;
    Symbol *owner = recv->kind == AST_PATH && array_length(recv->as.path.parts) == 1
                        ? recv->sym : NULL;
    bool through_field = node->sema.owned_array_field != NULL;
    CallResultContents own_children = through_field ? CALL_RESULT_OWN_CONTENTS : scoped_contents(owner);
    bool owned_result = through_field || symbol_owns_array_slots(node->sema.extracted_from);

    size_t saved = cg->next_off;
    size_t arr = reg_alloc(cg, VSLOT);
    gen_expr_owned(cg, recv, arr, true);   /* the array value: read, not stored */

    switch (node->sema.builtin) {
        case BUILTIN_ARRAY_PUSH:
            if (argc >= 1) {
                size_t v = reg_alloc(cg, esize);
                ASTNode *value = *(ASTNode **)array_get(args, 0);
                CallResultContents adopt = gen_aggregate_input(cg, value, v, et, own_children);
                /* A store whose ownership was checked (fresh or `move`) is a
                   transfer, whoever owns the array: the element adoption
                   below marks the slot. */
                bool checked = through_field || adopt != CALL_RESULT_DEFAULT;
                emit_n(cg, OP_APPEND, arr, v, checked, esize);
                gen_slot_adoption(cg, value, et, arr, v, 0,
                                  ADOPT_LAST | (through_field ? ADOPT_INTO_OWNED_FIELD : 0), adopt);
                reg_free(cg, esize);
            }
            break;
        case BUILTIN_ARRAY_POP:
            emit_n(cg, OP_ARRAY_POP, arr, dest, 0,
                                owned_result ? own_kind(cg, dest, node->type) :
                                own_children ? OWN_POOLED : OWN_DURABLE);
            break;
        case BUILTIN_ARRAY_INSERT:
            if (argc >= 2) {
                size_t idx = reg_alloc(cg, type_size(it));
                gen_expr_as(cg, *(ASTNode **)array_get(args, 0), idx, it);
                size_t v = reg_alloc(cg, esize);
                ASTNode *value = *(ASTNode **)array_get(args, 1);
                CallResultContents adopt = gen_aggregate_input(cg, value, v, et, own_children);
                bool checked = through_field || adopt != CALL_RESULT_DEFAULT;
                emit_n(cg, OP_ARRAY_INSERT, arr, idx, v, checked);
                gen_slot_adoption(cg, value, et, arr, v, idx,
                                  ADOPT_ELEMENT | (through_field ? ADOPT_INTO_OWNED_FIELD : 0), adopt);
                reg_free(cg, type_size(it) + esize);
            }
            break;
        case BUILTIN_ARRAY_REMOVE:
            if (argc >= 1) {
                size_t idx = reg_alloc(cg, type_size(it));
                gen_expr_as(cg, *(ASTNode **)array_get(args, 0), idx, it);
                emit_n(cg, OP_ARRAY_REMOVE, arr, idx, dest,
                                    owned_result ? own_kind(cg, dest, node->type) :
                                    own_children ? OWN_POOLED : OWN_DURABLE);
                reg_free(cg, type_size(it));
            }
            break;
        case BUILTIN_ARRAY_SWAP: {
            size_t left = reg_alloc(cg, type_size(it));
            size_t right = reg_alloc(cg, type_size(it));
            gen_expr_as(cg, *(ASTNode **)array_get(args, 0), left, it);
            gen_expr_as(cg, *(ASTNode **)array_get(args, 1), right, it);
            emit_abc(cg, OP_ARRAY_SWAP, arr, left, right);
            break;
        }
        default:
            break;
    }
    release_regs(cg, saved, cg->next_off);
    cg->next_off = saved;
}

static void gen_index_borrow(Codegen *cg, ASTNode *value, size_t dest, size_t array) {
    Type *it = cg->sema->types.int_type;
    size_t index = reg_alloc(cg, type_size(it));
    gen_expr_owned(cg, value->as.index.target, array, false);
    gen_expr_as(cg, value->as.index.index, index, it);
    emit_abc(cg, OP_GETINDEX, dest, array, index);
    emit_abc(cg, OP_ARRAY_BORROW, array, 1, 0);
    reg_free(cg, type_size(it));
}

static void gen_call_to(Codegen *cg, ASTNode *node, size_t dest, CallResultContents contents) {
    if (node->sema.builtin >= BUILTIN_CHANNEL_NEW && node->sema.builtin <= BUILTIN_CHANNEL_UNSENT) {
        Array *args = node->as.call.args;
        size_t saved = cg->next_off;
        ASTNode *first = *(ASTNode **)array_get(args, 0);
        bool send = node->sema.builtin == BUILTIN_CHANNEL_SEND || node->sema.builtin == BUILTIN_CHANNEL_TRY_SEND;
        bool receive = node->sema.builtin == BUILTIN_CHANNEL_RECEIVE || node->sema.builtin == BUILTIN_CHANNEL_TRY_RECEIVE;
        if (send || receive) {
            Type *element = *(Type **)array_get(first->type->type_args, 0);
            size_t block = reg_alloc(cg, 2 * VSLOT + (send ? type_size(element) : 0));
            gen_expr_as_owned(cg, first, block, first->type, true);
            size_t payload = block + VSLOT;
            if (send) {
                ASTNode *value = *(ASTNode **)array_get(args, 1);
                gen_expr_as_owned(cg, value, payload, element, false);
                handoff(cg, value, payload); track_owner(cg, payload, element);
            }
            ASTNode *token = *(ASTNode **)array_get(args, send ? 2 : 1);
            gen_expr_as_owned(cg, token, payload + (send ? type_size(element) : 0), token->type, true);
            emit_abc(cg, send ? OP_CHANNEL_SEND : OP_CHANNEL_RECEIVE, dest, block,
                node->sema.builtin == BUILTIN_CHANNEL_TRY_SEND || node->sema.builtin == BUILTIN_CHANNEL_TRY_RECEIVE);
            if (send) disarm_owner(cg, owner_at(cg, payload));
        } else {
            size_t receiver = reg_alloc(cg, node_size(first));
            gen_expr_as_owned(cg, first, receiver, first->type, true);
            switch (node->sema.builtin) {
            case BUILTIN_CHANNEL_NEW: emit_abc(cg, OP_CHANNEL_NEW, dest, receiver, 0); break;
            case BUILTIN_CHANNEL_CLONE: emit_abc(cg, OP_CHANNEL_CLONE, dest, receiver, 0); break;
            case BUILTIN_CHANNEL_CLOSE: emit_abc(cg, OP_CHANNEL_CLOSE, dest, receiver, 0); break;
            case BUILTIN_CHANNEL_STATUS: emit_abc(cg, OP_CHANNEL_STATUS, dest, receiver, 0); break;
            case BUILTIN_CHANNEL_VALUE: case BUILTIN_CHANNEL_UNSENT:
                emit_n(cg, OP_CHANNEL_TAKE, dest, receiver, type_size(node->type), node->sema.builtin == BUILTIN_CHANNEL_UNSENT); break;
            default: break;
            }
        }
        release_regs(cg, saved, cg->next_off); cg->next_off = saved;
        return;
    }
    if (node->sema.builtin >= BUILTIN_CANCELLATION_SOURCE && node->sema.builtin <= BUILTIN_CANCELLATION_QUERY) {
        if (node->sema.builtin == BUILTIN_CANCELLATION_SOURCE) emit_abc(cg, OP_CANCELLATION_SOURCE, dest, 0, 0);
        else {
            size_t saved = cg->next_off, receiver = reg_alloc(cg, VSLOT);
            ASTNode *value = *(ASTNode **)array_get(node->as.call.args, 0);
            gen_expr_as_owned(cg, value, receiver, value->type, true);
            OpCode operation = node->sema.builtin == BUILTIN_CANCELLATION_CLONE ? OP_CANCELLATION_CLONE :
                node->sema.builtin == BUILTIN_CANCELLATION_TOKEN ? OP_CANCELLATION_TOKEN :
                node->sema.builtin == BUILTIN_CANCELLATION_REQUEST ? OP_CANCELLATION_REQUEST : OP_CANCELLATION_QUERY;
            emit_abc(cg, operation, dest, receiver, 0);
            release_regs(cg, saved, cg->next_off); cg->next_off = saved;
        }
        return;
    }
    if (node->sema.builtin >= BUILTIN_ATOMIC_NEW && node->sema.builtin <= BUILTIN_ATOMIC_FETCH_SUB) {
        Array *args = node->as.call.args;
        size_t saved = cg->next_off;
        ASTNode *first = *(ASTNode **)array_get(args, 0);
        bool create = node->sema.builtin == BUILTIN_ATOMIC_NEW;
        Type *owner = create ? node->type : first->type;
        Type *element = *(Type **)array_get(owner->type_args, 0);
        size_t width = type_size(element), block = reg_alloc(cg, create ? width : VSLOT + (array_length(args) - 1) * width);
        gen_expr_as_owned(cg, first, block, create ? element : owner, true);
        for (size_t i = 1; i < array_length(args); i++)
            gen_expr_as_owned(cg, *(ASTNode **)array_get(args, i), block + VSLOT + (i - 1) * width, element, true);
        if (create) emit_abc(cg, OP_ATOMIC_NEW, dest, block, width);
        else if (node->sema.builtin == BUILTIN_ATOMIC_CLONE) emit_abc(cg, OP_ATOMIC_CLONE, dest, block, 0);
        else {
            VMAtomicOperation operation = node->sema.builtin == BUILTIN_ATOMIC_LOAD ? VM_ATOMIC_LOAD :
                node->sema.builtin == BUILTIN_ATOMIC_STORE ? VM_ATOMIC_STORE :
                node->sema.builtin == BUILTIN_ATOMIC_EXCHANGE ? VM_ATOMIC_EXCHANGE :
                node->sema.builtin == BUILTIN_ATOMIC_COMPARE_EXCHANGE ? VM_ATOMIC_COMPARE_EXCHANGE :
                node->sema.builtin == BUILTIN_ATOMIC_FETCH_ADD ? VM_ATOMIC_FETCH_ADD : VM_ATOMIC_FETCH_SUB;
            emit_n(cg, OP_ATOMIC_VALUE, dest, block, width, operation);
        }
        release_regs(cg, saved, cg->next_off); cg->next_off = saved;
        return;
    }
    if (node->sema.builtin == BUILTIN_SHARED_WITH_LOCKS) {
        Array *args = node->as.call.args;
        size_t count = array_length(args) - 1, saved = cg->next_off;
        size_t block = reg_alloc(cg, (count + 1) * VSLOT);
        for (size_t i = 0; i <= count; i++) {
            ASTNode *value = *(ASTNode **)array_get(args, i);
            size_t slot = i == count ? block : block + (i + 1) * VSLOT;
            gen_expr_as_owned(cg, value, slot, node->as.call.callee->type->params[i], true);
        }
        emit_abc(cg, OP_SHARED_WITH_LOCKS, dest, block, count);
        release_regs(cg, saved, cg->next_off); cg->next_off = saved;
        return;
    }
    if (node->sema.builtin >= BUILTIN_SHARED_NEW && node->sema.builtin <= BUILTIN_SHARED_WITH_LOCK) {
        size_t saved = cg->next_off;
        ASTNode *value = *(ASTNode **)array_get(node->as.call.args, 0);
        if (node->sema.builtin == BUILTIN_SHARED_NEW) {
            Type *type = *(Type **)array_get(node->type->type_args, 0);
            size_t source = reg_alloc(cg, type_size(type));
            gen_expr_as_owned(cg, value, source, type, false);
            handoff(cg, value, source); track_owner(cg, source, type);
            uint64_t descriptor = ((uint64_t)drop_type(cg, type) << 32) | (uint32_t)type_size(type);
            size_t layout = reg_alloc(cg, sizeof descriptor);
            int constant = function_add_const(cg->fn, const_int((int64_t)descriptor));
            emit_bxn(cg, OP_LOADK, layout, constant, KIND_INT64);
            emit_abc(cg, OP_SHARED_NEW, dest, source, layout);
            disarm_owner(cg, owner_at(cg, source));
        } else {
            size_t receiver = reg_alloc(cg, VSLOT);
            size_t operation = node->sema.builtin == BUILTIN_SHARED_WITH_LOCK ? reg_alloc(cg, VSLOT) : 0;
            gen_expr_as_owned(cg, value, receiver, value->type, true);
            if (node->sema.builtin == BUILTIN_SHARED_WITH_LOCK) {
                ASTNode *callback = *(ASTNode **)array_get(node->as.call.args, 1);
                gen_expr_as_owned(cg, callback, operation, callback->type, true);
                emit_abc(cg, OP_SHARED_WITH_LOCK, dest, receiver, type_size(node->type));
            } else emit_abc(cg, OP_SHARED_CLONE, dest, receiver, 0);
        }
        release_regs(cg, saved, cg->next_off); cg->next_off = saved;
        return;
    }
    if (node->sema.builtin == BUILTIN_THREAD_SPAWN) {
        Array *args = node->as.call.args;
        size_t count = array_length(args) - 1, saved = cg->next_off;
        size_t block = reg_alloc(cg, VSLOT);
        size_t *offsets = arena_alloc(cg->arena, (count ? count : 1) * sizeof *offsets);
        if (!offsets) { cg->sema->had_error = true; return; }
        for (size_t i = 0; i < count; i++) offsets[i] = reg_alloc(cg, type_size(node->as.call.callee->type->params[i]));
        for (size_t i = 0; i <= count; i++) {
            ASTNode *value = *(ASTNode **)array_get(args, i);
            Type *type = node->as.call.callee->type->params[i];
            size_t slot = i == count ? block : offsets[i];
            gen_expr_as_owned(cg, value, slot, type, false);
            handoff(cg, value, slot);
            track_owner(cg, slot, type); /* guard until the packet clears its slot */
        }
        emit_abc(cg, OP_THREAD_SPAWN, dest, block, count);
        disarm_owner(cg, owner_at(cg, block));
        for (size_t i = 0; i < count; i++) disarm_owner(cg, owner_at(cg, offsets[i]));
        release_regs(cg, saved, cg->next_off); cg->next_off = saved;
        return;
    }
    if (node->sema.builtin == BUILTIN_THREAD_JOIN) {
        size_t saved = cg->next_off, receiver = reg_alloc(cg, VSLOT);
        gen_expr_to(cg, *(ASTNode **)array_get(node->as.call.args, 0), receiver);
        emit_abc(cg, OP_THREAD_JOIN, dest, receiver, type_size(node->type));
        release_regs(cg, saved, cg->next_off); cg->next_off = saved;
        return;
    }
    if (node->sema.builtin >= BUILTIN_THREAD_JOIN_RESULT && node->sema.builtin <= BUILTIN_THREAD_OUTCOME_VALUE) {
        size_t saved = cg->next_off, receiver = reg_alloc(cg, VSLOT);
        ASTNode *handle = *(ASTNode **)array_get(node->as.call.args, 0);
        gen_expr_to(cg, handle, receiver);
        switch (node->sema.builtin) {
        case BUILTIN_THREAD_JOIN_RESULT: {
            Type *value = *(Type **)array_get(handle->type->type_args, 0);
            uint64_t descriptor = ((uint64_t)drop_type(cg, value) << 32) | (uint32_t)type_size(value);
            size_t layout = reg_alloc(cg, sizeof descriptor);
            int constant = function_add_const(cg->fn, const_int((int64_t)descriptor));
            emit_bxn(cg, OP_LOADK, layout, constant, KIND_INT64);
            emit_abc(cg, OP_THREAD_JOIN_RESULT, dest, receiver, layout);
            break;
        }
        case BUILTIN_THREAD_OUTCOME_OK: emit_abc(cg, OP_THREAD_OUTCOME_OK, dest, receiver, 0); break;
        case BUILTIN_THREAD_OUTCOME_ERROR: emit_abc(cg, OP_THREAD_OUTCOME_ERROR, dest, receiver, 0); break;
        case BUILTIN_THREAD_OUTCOME_TRACE: emit_abc(cg, OP_THREAD_OUTCOME_TRACE, dest, receiver, 0); break;
        case BUILTIN_THREAD_OUTCOME_VALUE: emit_abc(cg, OP_THREAD_OUTCOME_VALUE, dest, receiver, type_size(node->type)); break;
        default: break;
        }
        release_regs(cg, saved, cg->next_off); cg->next_off = saved;
        return;
    }
    if (node->sema.builtin == BUILTIN_REFERENCE) {
        gen_expr_to(cg, *(ASTNode **)array_get(node->as.call.args, 0), dest);
        return;
    }
    if (node->sema.builtin == BUILTIN_MALLOC_STRING) {
        emit_abc(cg, OP_NEWSTRING, dest, 0, 0);
        return;
    }
    if (node->sema.builtin == BUILTIN_FREE) {
        ASTNode *value = *(ASTNode **)array_get(node->as.call.args, 0);
        size_t pointer = reg_alloc(cg, VSLOT);
        if (value->kind == AST_PATH && array_length(value->as.path.parts) == 1 && value->sym &&
            value->sym->is_global && value->sym->kind == SYM_VALUE && type_owns_value(value->sym->type))
            emit(cg, INSTR_ABX(OP_MOVE_GLOBAL, pointer, value->sym->slot));
        else gen_expr_to(cg, value, pointer);
        handoff(cg, value, pointer);
        emit(cg, INSTR_ABX(OP_DROP_TYPED, pointer, drop_type(cg, value->type->referent ? value->type->referent : value->type)));
        reg_free(cg, VSLOT);
        return;
    }

    if (node->sema.builtin != BUILTIN_NONE) {
        gen_array_builtin(cg, node, dest);
        return;
    }
    ASTNode *callee = node->as.call.callee;
    Array *args = node->as.call.args;
    size_t argc = array_length(args);
    Symbol *target = callee->sym;
    Type *ft = callee->type;

    /* A native call needs no callee value: the arguments are laid out at
       R[base..] the way a C struct would be â€” each at its natural alignment,
       in declaration order â€” and the native writes its result at the base. */
    if (target && target->native_id >= 0 && !(target->is_method && !target->is_global &&
        target->declaring_type && target->declaring_type->kind == TYPE_OBJ)) {
        size_t *offs = (size_t *)arena_alloc(cg->arena,
                                             sizeof(size_t) * (argc ? argc : 1));
        size_t off = 0, max_align = 1;
        for (size_t i = 0; i < argc; i++) {
            Type *pt = (ft && ft->kind == TYPE_FUNC && i < ft->param_count)
                           ? ft->params[i] : NULL;
            size_t a = type_align(pt);
            if (a > max_align) max_align = a;
            off = (off + a - 1) & ~(a - 1);
            offs[i] = off;
            off += type_size(pt);
        }
        off = (off + max_align - 1) & ~(max_align - 1);
        size_t need = off > node_size(node) ? off : node_size(node);
        if (need == 0) need = 1;
        size_t saved = cg->next_off;
        size_t base = native_regs(cg, need);
        for (size_t i = 0; i < argc; i++) {
            ASTNode *arg = *(ASTNode **)array_get(args, i);
            Type *pt = (ft && ft->kind == TYPE_FUNC && i < ft->param_count)
                           ? ft->params[i] : NULL;
            /* A native borrows its arguments and never retains them. */
            gen_expr_as_owned(cg, arg, base + offs[i], pt, true);
        }
        for (size_t i = 0; i < argc; i++)
            if (type_param_moves(ft, i)) handoff(cg, *(ASTNode **)array_get(args, i), base + offs[i]);
        release_regs(cg, base, base + node_size(node));
        emit_n(cg, OP_CALLNATIVE, base, target->native_id, off,
                            own_kind(cg, dest, node->type));
        if (node->type && node->type->kind != TYPE_VOID && base != dest)
            emit_n(cg, OP_MOVEN, dest, base, 0, node_size(node));
        release_regs(cg, saved, cg->next_off);
        cg->next_off = saved;
        return;
    }

    /* Intrinsic inline construction; matching `::new` functions use normal calls. */
    if (!target && ft && ft->kind == TYPE_PACKED) {
        if (ft->count && argc) {
            /* Stage the complete value before writing the destination: an
               assignment such as p = Pair(p.y, p.x) must read the old p. */
            size_t saved = cg->next_off;
            size_t value = reg_alloc(cg, type_size(ft));
            emit_abc(cg, OP_ZERO, value, type_size(ft), 0);
            for (size_t i = 0; i < argc; i++) {
                ASTNode *arg = *(ASTNode **)array_get(args, i);
                gen_expr_as(cg, arg, value + type_packed_offset(ft, i), type_packed_element(ft, i));
            }
            emit_n(cg, OP_MOVEN, dest, value, 0, type_size(ft));
            release_regs(cg, saved, cg->next_off);
            cg->next_off = saved;
            return;
        }
        if (argc == 1) {
            gen_expr_as(cg, *(ASTNode **)array_get(args, 0), dest, node->type);
            return;
        }
        emit_abc(cg, OP_ZERO, dest, node_size(node), 0);
        return;
    }

    bool recv_once = target && target->kind == SYM_MEMBER && !target->is_static && !target->is_global &&
                     argc > 0 && callee->kind == AST_MEMBER_ACCESS &&
                     !callee->as.member_access.is_static &&
                     *(ASTNode **)array_get(args, 0) == callee->as.member_access.object;
    /* Keep borrow registers below the call block; the callee reuses the
       caller's registers above its arguments. */
    size_t saved = cg->next_off;
    size_t *borrow_regs = NULL;
    size_t base = reg_alloc(cg, VSLOT);   /* callee */
    size_t *offs = (size_t *)arena_alloc(cg->arena, sizeof(size_t) * (argc ? argc : 1));
    for (size_t i = 0; i < argc; i++) {
        size_t sz = (ft && ft->kind == TYPE_FUNC && i < ft->param_count)
                        ? type_size(ft->params[i]) : VSLOT;
        offs[i] = reg_alloc(cg, sz) - base;
    }
    /* A method called on an expression (`f().m()`): the receiver is both read
       (to load the method's value) and passed as argument 0, so evaluate it
       once and read the member from that slot. */
    /* A non-static member has no local/global slot of its own, so load it from
       the object it belongs to (e.g. a function stored in a `{}` member). */
    if (callee->sema.super_call || (target && target->is_method && type_is_runtime_resource(target->declaring_type))) {
        ASTNode *body = target->init ? target->init : target->decl;
        Function *implementation = target->native_id >= 0 ? native_thunk(cg, target)
            : gen_function(cg, body, target->name);
        int k = function_add_const(cg->fn, const_func(implementation));
        emit(cg, INSTR_ABX(OP_LOADK, base, k));
        recv_once = false;
    } else if (target && target->virtual_slot && argc) {
        ASTNode *recv = *(ASTNode **)array_get(args, 0);
        gen_expr_as_owned(cg, recv, base + offs[0], ft->params[0], false);
        emit_n(cg, OP_GETFIELD, base, base + offs[0], target->virtual_slot->slot, VSLOT);
        recv_once = true;
    } else if (recv_once) {
        ASTNode *recv = *(ASTNode **)array_get(args, 0);
        Type *pt0 = (ft && ft->kind == TYPE_FUNC && ft->param_count > 0) ? ft->params[0]
                                                                        : NULL;
        size_t rl = base + offs[0];
        if (borrow_regs && borrow_regs[0])
            gen_index_borrow(cg, recv, rl, borrow_regs[0] - 1);
        else
            gen_expr_as_owned(cg, recv, rl, pt0, false);
        Type *ot = recv->type;
        if (ot && ot->kind == TYPE_PACKED && ot->count > 0) {
            size_t off = rl + type_packed_member_offset(ot, target);
            emit_n(cg, OP_MOVEN, base, off, 0, type_size(target->type));
        } else {
            emit_n(cg, OP_GETFIELD, base, rl, target->slot,
                                type_size(target->type));
        }
    } else if (target && !(target->kind == SYM_MEMBER && !target->is_static && !target->is_global)) {
        gen_symbol_to(cg, target, base);
    } else {
        gen_expr_to(cg, callee, base);
    }
    for (size_t i = 0; i < argc; i++) {
        if (recv_once && i == 0) continue;   /* already evaluated into its slot */
        ASTNode *arg = *(ASTNode **)array_get(args, i);
        Type *pt = (ft && ft->kind == TYPE_FUNC && i < ft->param_count) ? ft->params[i] : NULL;
        if (borrow_regs && borrow_regs[i]) {
            gen_index_borrow(cg, arg, base + offs[i], borrow_regs[i] - 1);
            continue;
        }
        /* The callee may store the argument: it must be heap-owned. */
        gen_expr_as_owned(cg, arg, base + offs[i], pt, false);
    }
    for (size_t i = 0; i < argc; i++) {
        ASTNode *arg = *(ASTNode **)array_get(args, i);
        if (type_param_moves(ft, i)) handoff(cg, arg, base + offs[i]);
    }
    Type *signature = callee->type;
    (void)contents;
    (void)signature;
    /* A callee may align and relocate its packed parameters. Preserve owned
       borrowed arguments before entry, while their original slots are valid. */
    release_regs(cg, base, cg->next_off);
    emit_n(cg, OP_CALL, base, argc,
                        CALL_RESULT_DEFAULT,
                        own_kind(cg, dest, node->type));
    for (size_t i = 0; borrow_regs && i < argc; i++) {
        if (borrow_regs[i]) emit_abc(cg, OP_ARRAY_BORROW, borrow_regs[i] - 1, 0, 0);
    }
    if (base != dest)
        emit_n(cg, OP_MOVEN, dest, base, 0, node_size(node));
    release_regs(cg, saved, cg->next_off);
    cg->next_off = saved;
}

/* ------------------------------------------------------------------ */
/* Expressions                                                        */
/* ------------------------------------------------------------------ */

static void gen_move_to(Codegen *cg, ASTNode *source, size_t dest) {
    size_t saved = cg->next_off;
    if (source->kind == AST_PATH) {
        Array *symbols = source->sema.syms;
        size_t count = array_length(symbols);
        Symbol *symbol = count ? *(Symbol **)array_get(symbols, count - 1) : source->sym;
        if (count <= 1 && symbol && symbol->is_global) {
            emit(cg, INSTR_ABX(OP_MOVE_GLOBAL, dest, symbol->slot));
        } else if (count <= 1 && symbol && local_get(cg, symbol) != NO_REG) {
            gen_symbol_to(cg, symbol, dest);
            disarm_owner(cg, owner_at(cg, local_get(cg, symbol)));
        } else if (count <= 1 && symbol && cap_index(cg, symbol) >= 0) {
            emit_abc(cg, OP_EXTRACT_UPVAL, dest, cap_index(cg, symbol), 0);
        } else if (count > 1) {
            Type *type = NULL; bool temporary = false;
            size_t parent = gen_chain_loc(cg, symbols, count - 1, &type, &temporary);
            emit_abc(cg, OP_EXTRACT_FIELD, dest, parent, symbol->slot);
        } else if (symbol && cg->default_obj_off != NO_REG && symbol->kind == SYM_MEMBER) {
            emit_abc(cg, OP_EXTRACT_FIELD, dest, cg->default_obj_off, symbol->slot);
        }
    } else if (source->kind == AST_MEMBER_ACCESS) {
        size_t parent = reg_alloc(cg, VSLOT);
        gen_expr_to(cg, source->as.member_access.object, parent);
        emit_abc(cg, OP_EXTRACT_FIELD, dest, parent, source->sym->slot);
    } else if (source->kind == AST_INDEX) {
        size_t parent = reg_alloc(cg, VSLOT);
        size_t index = reg_alloc(cg, type_size(cg->sema->types.int_type));
        gen_expr_to(cg, source->as.index.target, parent);
        gen_expr_as(cg, source->as.index.index, index, cg->sema->types.int_type);
        emit_abc(cg, OP_EXTRACT_INDEX, dest, parent, index);
    }
    release_regs(cg, saved, cg->next_off);
    cg->next_off = saved;
}

static void gen_expr_raw(Codegen *cg, ASTNode *node, size_t dest) {
    CallResultContents own_children = cg->own_literal_children;
    cg->own_literal_children = CALL_RESULT_DEFAULT;
    if (!node) { emit_abc(cg, OP_LOADNIL, dest, 0, 0); return; }
    if (node == cg->reference_source) {
        emit_n(cg, OP_MOVEN, dest, cg->reference_slot, 0, VSLOT);
        return;
    }

    switch (node->kind) {
        case AST_NUMBER_LITERAL: {
            Const c;
            if (node->token.kind == TOKEN_FLOAT)
                c = const_float(atof(node->as.literal.value));
            else {
                /* 64-bit wide: a literal above int64 range is uint64, and the
                   bits must survive. Sema has already rejected anything out of
                   range, so a parse failure here can only mean a `0` value. */
                unsigned long long u = 0;
                parse_int_literal(node->as.literal.value, &u);
                c = const_int((int64_t)u);
            }
            int k = function_add_const(cg->fn, c);
            emit_bxn(cg, OP_LOADK, dest, k, kind_of(node->type));
            break;
        }

        case AST_STRING_LITERAL: {
            Const c = const_string(string_new_len(node->as.literal.value, node->as.literal.len));
            int k = function_add_const(cg->fn, c);
            emit_bxn(cg, OP_LOADK, dest, k, kind_of(node->type));
            break;
        }

        case AST_CHAR_LITERAL: {
            unsigned long long u = 0;
            parse_int_literal(node->as.literal.value, &u);
            Const c = const_int((int64_t)u);
            int k = function_add_const(cg->fn, c);
            emit_bxn(cg, OP_LOADK, dest, k, kind_of(node->type));
            break;
        }

        case AST_PATH:
            gen_path_to(cg, node, dest);
            break;

        case AST_NULL:
            emit_abc(cg, OP_LOADNIL, dest, 0, 0);
            break;

        case AST_MEMBER_ACCESS: {
            if (node->sema.bound_method) { gen_bound_method(cg, node, dest); break; }
            ASTNode *obj_node = node->as.member_access.object;
            size_t saved = cg->next_off;
            Type *ot = NULL;
            bool temp = false;
            /* The object is read here, never stored â€” except for a String's
               `buffer`, whose view aliases the string's bytes and can escape
               into a durable place. */
            bool ok = !(obj_node->type && obj_node->type->kind == TYPE_STRING &&
                        node->sym && node->sym->name &&
                        strcmp(node->sym->name, "buffer") == 0);
            bool saved_ok = cg->arena_ok;
            cg->arena_ok = ok;
            size_t obj = gen_expr_loc(cg, obj_node, &ot, &temp);
            cg->arena_ok = saved_ok;
            if (type_is_storage_reference(ot)) {
                size_t pointer = reg_alloc(cg, VSLOT);
                gen_reference_member_address(cg, obj, ot, node->sym, pointer);
                emit_n(cg, OP_LOADREF, dest, pointer, 0, node_size(node));
            } else if (ot && ot->kind == TYPE_PACKED && ot->count > 0) {
                size_t off = obj + type_packed_member_offset(ot, node->sym);
                emit_n(cg, OP_MOVEN, dest, off, 0, node_size(node));
            } else {
                emit_n(cg, OP_GETFIELD, dest, obj,
                                    node->sym ? node->sym->slot : 0, node_size(node));
            }
            release_regs(cg, saved, cg->next_off);
    cg->next_off = saved;
            break;
        }

        case AST_INDEX: {
            ASTNode *target = node->as.index.target;
            Type *tt = target ? target->type : NULL;
            if (tt && tt->kind == TYPE_PACKED && tt->count > 0) {
                size_t saved = cg->next_off;
                Type *bt = NULL;
                bool temp = false;
                size_t loc = gen_expr_loc(cg, target, &bt, &temp);
                size_t off = loc + (size_t)node->sema.const_index * type_size(tt->base);
                emit_n(cg, OP_MOVEN, dest, off, 0, node_size(node));
                release_regs(cg, saved, cg->next_off);
    cg->next_off = saved;
                break;
            }
            if (tt && tt->kind == TYPE_ARRAY) {
                size_t saved = cg->next_off;
                size_t arr = reg_alloc(cg, VSLOT);
                /* The array is read here, never stored. */
                gen_expr_owned(cg, target, arr, true);
                size_t idx = reg_alloc(cg, type_size(cg->sema->types.int_type));
                gen_expr_as(cg, node->as.index.index, idx, cg->sema->types.int_type);
                emit_abc(cg, OP_GETINDEX, dest, arr, idx);
                release_regs(cg, saved, cg->next_off);
    cg->next_off = saved;
                break;
            }
            emit_abc(cg, OP_LOADNIL, dest, 0, 0);
            break;
        }

        case AST_ARRAY_LITERAL: {
            Type *t = node->type;
            if (t && t->kind == TYPE_PACKED && t->count > 0) {
                /* A packed aggregate literal: lay the elements out inline. */
                if (type_packed_has_padding(t))
                    emit_abc(cg, OP_ZERO, dest, type_size(t), 0);
                Array *elems = node->as.array.elements;
                for (size_t i = 0; i < array_length(elems) && i < t->count; i++) {
                    ASTNode *e = *(ASTNode **)array_get(elems, i);
                    gen_expr_as(cg, e, dest + type_packed_offset(t, i), type_packed_element(t, i));
                }
                break;
            }
            if (t && t->kind == TYPE_ARRAY) {
                /* A heap array: allocate, then append each element. */
                Array *elems = node->as.array.elements;
                size_t esize = type_size(t->base);
                if (node->as.array.repeat && !node->sema.count_const) {
                    /* `[expr; n]` with a runtime count: start empty and let
                       the VM append n copies of the value (it is evaluated
                       once, like the constant form). */
                    emit_n(cg, OP_NEWARRAY, dest, esize, 0,
                                        own_kind(cg, dest, t));
                    (void)drop_type(cg, t);
            if (!node->sema.manual_alloc) track_owner(cg, dest, t);
                    size_t isz = type_size(cg->sema->types.int_type);
                    size_t cnt = reg_alloc(cg, isz);
                    gen_expr_as(cg, node->as.array.count_expr, cnt,
                                cg->sema->types.int_type);
                    size_t v = reg_alloc(cg, esize);
                    gen_aggregate_input(cg, node->as.array.repeat, v, t->base, false);
                    emit_n(cg, OP_ARRAY_REPEAT, dest, cnt, v, type_owns_value(t->base));
                    reg_free(cg, esize);
                    reg_free(cg, isz);
                    break;
                }
                size_t n = node->as.array.repeat ? node->sema.count
                                                 : array_length(elems);
                emit_n(cg, OP_NEWARRAY, dest, esize, n,
                                    own_kind(cg, dest, t));
                if (!node->sema.manual_alloc) track_owner(cg, dest, t);
                if (node->as.array.repeat) {
                    /* `[expr; n]`: evaluate once, append n times. */
                    size_t v = reg_alloc(cg, esize);
                    CallResultContents adopt = CALL_RESULT_DEFAULT;
                    if (n == 0)
                        gen_expr_as_owned(cg, node->as.array.repeat, v, t->base, false);
                    else
                        adopt = gen_aggregate_input(cg, node->as.array.repeat, v, t->base,
                                                     n == 1 ? own_children : CALL_RESULT_DEFAULT);
                    for (size_t i = 0; i < n; i++) {
                        emit_n(cg, OP_APPEND, dest, v, 0, esize);
                        gen_slot_adoption(cg, node->as.array.repeat, t->base, dest, v, 0, ADOPT_LAST, adopt);
                    }
                    reg_free(cg, esize);
                } else {
                    for (size_t i = 0; i < n; i++) {
                        ASTNode *e = *(ASTNode **)array_get(elems, i);
                        size_t v = reg_alloc(cg, esize);
                        CallResultContents adopt = gen_aggregate_input(cg, e, v, t->base, own_children);
                        emit_n(cg, OP_APPEND, dest, v, 0, esize);
                        gen_slot_adoption(cg, e, t->base, dest, v, 0, ADOPT_LAST, adopt);
                        reg_free(cg, esize);
                    }
                }
                /* A fixed `T[n]` cannot be resized, even through a `T[]` alias. */
                if (t->size != 0) emit_abc(cg, OP_ARRAY_FIXED, dest, 0, 0);
                break;
            }
            emit_abc(cg, OP_LOADNIL, dest, 0, 0);
            break;
        }

        case AST_CALL:
            gen_call_to(cg, node, dest, own_children);
            break;

        case AST_CONDITIONAL_EXPR: {
            ASTNode *cond = node->as.conditional.cond;
            size_t saved = cg->next_off;
            size_t saved_made = cg->made_local;
            size_t r = reg_alloc(cg, node_size(cond));
            gen_expr_owned(cg, cond, r, true);
            emit_n(cg, OP_TEST, r, 0, 0, kind_of(cond->type));
            int j_else = emit_jump(cg, OP_JMP, 0);
            release_regs(cg, saved, cg->next_off);
    cg->next_off = saved;

            /* Each branch decides whether its result is fresh or shared.
               Promote aliases on their own path, so a fresh result on the
               other path cannot suppress promotion of a borrowed value. */
            bool local = type_is_tagged(node->type) && local_at(cg, dest);
            cg->made_local = NO_REG;
            cg->own_literal_children = own_children;
            gen_expr_as(cg, node->as.conditional.then_expr, dest, node->type);
            if (node->sema.produces_owner) handoff(cg, node->as.conditional.then_expr, dest);
            if (local && cg->made_local != dest) promote(cg, dest, node->type);
            int j_end = emit_jump(cg, OP_JMP, 0);
            patch_jump(cg, j_else);
            release_regs(cg, saved, cg->next_off);
    cg->next_off = saved;
            cg->made_local = NO_REG;
            cg->own_literal_children = own_children;
            gen_expr_as(cg, node->as.conditional.else_expr, dest, node->type);
            if (node->sema.produces_owner) handoff(cg, node->as.conditional.else_expr, dest);
            if (local && cg->made_local != dest) promote(cg, dest, node->type);
            patch_jump(cg, j_end);
            release_regs(cg, saved, cg->next_off);
    cg->next_off = saved;
            cg->made_local = local ? dest : saved_made;
            break;
        }

        case AST_BINARY_EXPR: {
            ASTNode *ln = node->as.binary.left;
            ASTNode *rn = node->as.binary.right;
            TokenKind tk = node->as.binary.op.kind;

            /* `and` / `or` short-circuit: the right operand is only evaluated
               when the left one does not decide the result. TEST skips the next
               instruction when the left is truthy, so the truthy path comes
               first and the false path is jumped to. */
            if (token_is_word(node->as.binary.op, "and") ||
                token_is_word(node->as.binary.op, "or")) {
                bool is_and = token_is_word(node->as.binary.op, "and");
                Type *it = cg->sema->types.int_type;
                size_t left_base = cg->owned->length;
                size_t r = reg_alloc(cg, type_size(it));
                gen_expr_as_owned(cg, ln, r, it, true);
                close_temporaries(cg, left_base);
                emit_n(cg, OP_TEST, r, 0, 0, KIND_INT32);
                int j_false = emit_jump(cg, OP_JMP, 0);

                /* Left truthy: `and` is (right != 0), `or` is 1. */
                if (is_and) {
                    size_t right_base = cg->owned->length;
                    size_t r2 = reg_alloc(cg, type_size(it));
                    gen_expr_as_owned(cg, rn, r2, it, true);
                    size_t z = reg_alloc(cg, type_size(it));
                    emit_bxn(cg, OP_LOADK, z,
                                        function_add_const(cg->fn, const_int(0)), KIND_INT32);
                    emit_n(cg, OP_NE, r, r2, z, KIND_INT32);
                    reg_free(cg, 2 * type_size(it));
                    close_temporaries(cg, right_base);
                } else {
                    emit_bxn(cg, OP_LOADK, r,
                                        function_add_const(cg->fn, const_int(1)), KIND_INT32);
                }
                int j_end = emit_jump(cg, OP_JMP, 0);

                /* Left false: `and` is 0, `or` is (right != 0). */
                patch_jump(cg, j_false);
                if (is_and) {
                    emit_bxn(cg, OP_LOADK, r,
                                        function_add_const(cg->fn, const_int(0)), KIND_INT32);
                } else {
                    size_t right_base = cg->owned->length;
                    size_t r2 = reg_alloc(cg, type_size(it));
                    gen_expr_as_owned(cg, rn, r2, it, true);
                    size_t z = reg_alloc(cg, type_size(it));
                    emit_bxn(cg, OP_LOADK, z,
                                        function_add_const(cg->fn, const_int(0)), KIND_INT32);
                    emit_n(cg, OP_NE, r, r2, z, KIND_INT32);
                    reg_free(cg, 2 * type_size(it));
                    close_temporaries(cg, right_base);
                }
                patch_jump(cg, j_end);

                if (r != dest) emit_n(cg, OP_MOVEN, dest, r, 0, type_size(it));
                reg_free(cg, type_size(it));
                break;
            }

            bool cmp = (tk == TOKEN_EQUAL_EQUAL || tk == TOKEN_BANG_EQUAL ||
                        tk == TOKEN_LT || tk == TOKEN_GT ||
                        tk == TOKEN_LESS_EQUAL || tk == TOKEN_GREATER_EQUAL);

            /* A packed aggregate compares by its bytes; only == and != are
               allowed (sema enforces that). */
            if (cmp && ln->type && ln->type->kind == TYPE_PACKED && ln->type->count > 0) {
                size_t size = type_size(ln->type);
                size_t saved = cg->next_off;
                size_t l = operand_reg(cg, ln, ln->type);
                if (l == NO_REG) {
                    l = reg_alloc(cg, size);
                    gen_expr_owned(cg, ln, l, true);
                }
                size_t r = operand_reg(cg, rn, ln->type);
                if (r == NO_REG) {
                    r = reg_alloc(cg, size);
                    gen_expr_owned(cg, rn, r, true);
                }
                if (type_packed_has_padding(ln->type)) {
                    gen_packed_equal(cg, ln->type, dest, l, r);
                    if (tk == TOKEN_BANG_EQUAL)
                        emit_n(cg, OP_NOT, dest, dest, 0, KIND_INT32);
                } else {
                    OpCode op = (tk == TOKEN_EQUAL_EQUAL) ? OP_EQPACKED : OP_NEPACKED;
                    emit_n(cg, op, dest, l, r, size);
                }
                release_regs(cg, saved, cg->next_off);
    cg->next_off = saved;
                break;
            }

            /* Shifts: the result is the left operand's type, and the count is
               converted to a 64-bit value so an out-of-range count is caught
               at run time. `>>` is logical for unsigned values, arithmetic for
               signed ones. */
            if (tk == TOKEN_SHIFT_LEFT || tk == TOKEN_SHIFT_RIGHT) {
                Type *lt = ln->type;
                int kind = kind_of(lt);
                size_t saved = cg->next_off;
                size_t l = operand_reg(cg, ln, lt);
                if (l == NO_REG) {
                    l = reg_alloc(cg, type_size(lt));
                    gen_expr_as_owned(cg, ln, l, lt, true);
                }
                size_t r = operand_reg(cg, rn, cg->sema->types.int64_type);
                if (r == NO_REG) {
                    r = reg_alloc(cg, 8);
                    gen_expr_as_owned(cg, rn, r, cg->sema->types.int64_type, true);
                }
                OpCode op = (tk == TOKEN_SHIFT_LEFT) ? OP_SHL
                          : (type_is_unsigned(lt) ? OP_SHRU : OP_SAR);
                emit_n(cg, op, dest, l, r, kind);
                release_regs(cg, saved, cg->next_off);
    cg->next_off = saved;
                break;
            }

            /* `+` on two Strings concatenates through the same native
               interpolation uses: both operands in adjacent slots, the
               result in the first. */
            if (tk == TOKEN_PLUS && ln->type == cg->sema->types.string &&
                rn->type == cg->sema->types.string) {
                int concat_id = backend_native(cg, "str_concat");
                size_t saved = cg->next_off;
                size_t base = native_regs(cg, VSLOT);
                reg_alloc(cg, VSLOT);
                gen_expr_as_owned(cg, ln, base, cg->sema->types.string, true);
                gen_expr_as_owned(cg, rn, base + VSLOT, cg->sema->types.string, true);
                release_regs(cg, base, base + node_size(node));
        emit_n(cg, OP_CALLNATIVE, base, concat_id, 2 * VSLOT,
                                    own_kind(cg, dest, node->type));
                if (base != dest) emit_abc(cg, OP_MOVE, dest, base, 0);
                release_regs(cg, saved, cg->next_off);
    cg->next_off = saved;
                break;
            }

            /* Comparisons keep their operands' common type; arithmetic uses the
               promoted result type. */
            Type *opnd = cmp ? common_type(ln->type, rn->type) : node->type;
            int kind = kind_of(opnd);
            size_t saved = cg->next_off;
            size_t l = operand_reg(cg, ln, opnd);
            if (l == NO_REG) {
                l = reg_alloc(cg, type_size(opnd));
                gen_expr_as_owned(cg, ln, l, opnd, true);
            }
            size_t r = operand_reg(cg, rn, opnd);
            if (r == NO_REG) {
                r = reg_alloc(cg, type_size(opnd));
                gen_expr_as_owned(cg, rn, r, opnd, true);
            }
            bool flt = opnd && opnd->is_float;
            OpCode op;
            switch (tk) {
                case TOKEN_PLUS:          op = flt ? OP_ADD_FLOAT : OP_ADD_INT; break;
                case TOKEN_MINUS:         op = flt ? OP_SUB_FLOAT : OP_SUB_INT; break;
                case TOKEN_STAR:          op = flt ? OP_MUL_FLOAT : OP_MUL_INT; break;
                case TOKEN_SLASH:         op = flt ? OP_DIV_FLOAT : OP_DIV_INT; break;
                case TOKEN_PERCENT:       op = OP_MOD_INT; break;
                case TOKEN_AMP:           op = OP_BAND; break;
                case TOKEN_PIPE:          op = OP_BOR; break;
                case TOKEN_CARET:         op = OP_BXOR; break;
                case TOKEN_EQUAL_EQUAL:   op = OP_EQ; break;
                case TOKEN_BANG_EQUAL:    op = OP_NE; break;
                case TOKEN_LT:            op = OP_LT; break;
                case TOKEN_GT:            op = OP_GT; break;
                case TOKEN_LESS_EQUAL:    op = OP_LE; break;
                case TOKEN_GREATER_EQUAL: op = OP_GE; break;
                default:                  op = OP_ADD_INT; break;
            }
            emit_n(cg, op, dest, l, r, kind);
            release_regs(cg, saved, cg->next_off);
    cg->next_off = saved;
            break;
        }

        case AST_UNARY_EXPR: {
            if (token_is_word(node->as.unary.op, "ref")) {
                gen_address(cg, node->as.unary.operand, dest);
                break;
            }
            if (node->as.unary.op.kind == TOKEN_STAR) {
                size_t pointer = reg_alloc(cg, VSLOT);
                gen_expr_to(cg, node->as.unary.operand, pointer);
                emit_n(cg, OP_LOADREF, dest, pointer, 0, node_size(node));
                reg_free(cg, VSLOT);
                break;
            }
            if (token_is_word(node->as.unary.op, "move")) {
                gen_move_to(cg, node->as.unary.operand, dest);
                break;
            }
            ASTNode *on = node->as.unary.operand;
            Type *ot = node->type;
            TokenKind tk = node->as.unary.op.kind;
            if (tk != TOKEN_MINUS && tk != TOKEN_TILDE &&
                !token_is_word(node->as.unary.op, "not"))
                break;   /* unreachable: the parser rejects other unary operators */
            int kind = kind_of(ot);
            size_t saved = cg->next_off;
            size_t r = operand_reg(cg, on, ot);
            if (r == NO_REG) {
                r = reg_alloc(cg, type_size(ot));
                gen_expr_as_owned(cg, on, r, ot, true);
            }
            OpCode op = (tk == TOKEN_MINUS)
                            ? ((ot && ot->is_float) ? OP_NEG_FLOAT : OP_NEG_INT)
                        : (tk == TOKEN_TILDE) ? OP_BNOT
                                              : OP_NOT;
            emit_n(cg, op, dest, r, 0, kind);
            release_regs(cg, saved, cg->next_off);
    cg->next_off = saved;
            break;
        }

        case AST_TABLE_LITERAL: {
            Type *t = node->type;
            if (own_children && !ast_table_fields_independent(node))
                own_children = CALL_RESULT_DEFAULT;
            size_t fields_n = t ? t->size : 0;
            int ownership = own_kind(cg, dest, t);
            emit_bxn(cg, OP_NEWOBJ, dest, fields_n, ownership);
            (void)drop_type(cg, t);
            if (!node->sema.manual_alloc) track_owner(cg, dest, t);
            Array *fields = node->as.table.fields;

            /* The object is built in declaration order: each member takes the
               value the literal writes for it, else its declared default.
               A default may read a member declared before it (`check_table`
               enforces that), whose value is stored by the time it runs. A
               tagged default (`s = ""`, `xs = [0; 16]`) allocates a fresh
               value per construction, so no two instances share one. */
            if (t && t->members) {
                /* Methods are available before any field default can call them. */
                for (size_t i = 0; i < array_length(t->members->symbols); i++) {
                    Symbol *m = *(Symbol **)array_get(t->members->symbols, i);
                    if (!m || !m->is_method || m->is_generic || m->is_global || !m->init) continue;
                    size_t v = reg_alloc(cg, VSLOT);
                    size_t saved_obj = cg->default_obj_off;
                    cg->default_obj_off = dest;
                    gen_expr_to(cg, m->init, v);
                    cg->default_obj_off = saved_obj;
                    emit_n(cg, OP_SETFIELD, dest, m->slot, v, VSLOT);
                    reg_free(cg, VSLOT);
                }
                Array *ms = t->members->symbols;
                for (size_t i = 0; i < array_length(ms); i++) {
                    Symbol *m = *(Symbol **)array_get(ms, i);
                    if (!m || m->is_global || m->kind == SYM_TYPE || m->is_method || m->is_generic) continue;
                    ASTNode *value = ast_table_field_value(node, m);
                    if (!value) value = m->init;   /* nothing to start it with */
                    if (!value) continue;
                    size_t sz = type_size(m->type);
                    size_t v = reg_alloc(cg, sz);
                    size_t saved_obj = cg->default_obj_off;
                    cg->default_obj_off = dest;
                    /* A fresh value stored into a heap-valued field establishes
                       the field's ownership (a `move` does the same); shared
                       constants and aliases stay unowned. */
                    CallResultContents own = m->owns_array_field ||
                                             type_is_tagged(m->type)
                        ? CALL_RESULT_OWN_CONTENTS : own_children;
                    CallResultContents adopt = gen_aggregate_input(cg, value, v, m->type, own);
                    cg->default_obj_off = saved_obj;
                    emit_n(cg, OP_SETFIELD, dest, m->slot, v, sz);
                    int field_mode = m->owns_array_field ? ADOPT_PERSISTENT_FIELD : 0;
                    if (m->owns_array_field && type_is_tagged(m->type->base))
                        field_mode |= ADOPT_FIELD_OWNS_ELEMENTS;
                    gen_slot_adoption(cg, value, m->type, dest, v, m->slot,
                                      ADOPT_FIELD | field_mode, adopt);
                    reg_free(cg, sz);
                }
            }
            /* Static members declared in the literal (`::name = value`). */
            for (size_t i = 0; i < array_length(fields); i++) {
                ASTNode *field = *(ASTNode **)array_get(fields, i);
                if (field && field->kind == AST_MEMBER_ASSIGN &&
                    field->as.member_assign.is_static && field->sym)
                    gen_assign(cg, field->sym, t, field->as.member_assign.value);
            }
            /* Initializer statements (`member.member = value`): the object is
               built, so they run after every member and every static, in
               source order. `default_obj_off` is what makes a bare `go` in
               one of them mean the object under construction â€” the same
               mechanism a member default uses. A declared type's own come
               first (they are the type body's), then the literal's. */
            if (t && t->initializers) {
                for (size_t i = 0; i < array_length(t->initializers); i++) {
                    ASTNode *field = *(ASTNode **)array_get(t->initializers, i);
                    size_t saved_obj = cg->default_obj_off;
                    cg->default_obj_off = dest;
                    gen_stmt(cg, field);
                    cg->default_obj_off = saved_obj;
                }
            }
            for (size_t i = 0; i < array_length(fields); i++) {
                ASTNode *field = *(ASTNode **)array_get(fields, i);
                if (!field || field->kind != AST_MEMBER_ASSIGN ||
                    field->as.member_assign.is_static)
                    continue;
                size_t saved_obj = cg->default_obj_off;
                cg->default_obj_off = dest;
                gen_stmt(cg, field);
                cg->default_obj_off = saved_obj;
            }
            break;
        }

        case AST_FUNC_LITERAL: {
            /* `gen_assign` named the literal after its binding, if it had
               one; consuming it here keeps a nested literal from inheriting
               the outer name. */
            Function *fn = gen_function(cg, node, cg->fn_name ? cg->fn_name : "anon");
            cg->fn_name = NULL;
            Array *ups = node->sema.upvalues;
            size_t nup = ups ? array_length(ups) : 0;
            if (nup == 0 || fn->up_count == 0) {
                int k = function_add_const(cg->fn, const_func(fn));
                emit(cg, INSTR_ABX(OP_LOADK, dest, k));
                break;
            }
            /* Evaluate the captured values into a contiguous block laid out the
               same way as the closure's storage, then build the closure. */
            size_t saved = cg->next_off;
            size_t src = reg_alloc(cg, fn->up_total);
            for (size_t i = 0; i < nup; i++) {
                Symbol *u = *(Symbol **)array_get(ups, i);
                gen_symbol_to(cg, u, src + fn->up_off[i]);
                if (!node->sema.infer_return_captures || !u || !u->is_owned ||
                    !scoped_ownership(u) || local_get(cg, u) == NO_REG)
                    promote(cg, src + fn->up_off[i], u ? u->type : NULL);
            }
            int k = function_add_const(cg->fn, const_func(fn));
            emit_n(cg, OP_CLOSURE, dest, k, src,
                                own_kind(cg, dest, node->type));
            for (size_t i = 0; i < array_length(node->as.func.move_captures); i++) {
                ASTNode *capture = *(ASTNode **)array_get(node->as.func.move_captures, i);
                handoff(cg, capture, NO_REG);
            }

            release_regs(cg, saved, cg->next_off);
    cg->next_off = saved;
            break;
        }

        case AST_INTERPOLATED_STRING: {
            /* Build the result in a byte buffer, part by part: each part is
               formatted straight into it, so nothing is allocated per part and
               the result is one String. A top-level interpolation builds in
               the shared scratch builder (`str_buf_scratch`), which
               `str_buf_build` empties instead of freeing; a nested one gets a
               fresh array, so two live interpolations never share it. The add
               native is chosen by the part's static kind (a boxed value cannot
               tell a uint64 from an int64). */
            int add_str_id = backend_native(cg, "str_buf_add_str");
            int add_int_id = backend_native(cg, "str_buf_add_int");
            int add_uint32_id = backend_native(cg, "str_buf_add_uint32");
            int add_uint64_id = backend_native(cg, "str_buf_add_uint64");
            int add_float_id = backend_native(cg, "str_buf_add_float");
            int add_any_id = backend_native(cg, "str_buf_add_any");
            int build_id = backend_native(cg, "str_buf_build");
            Array *parts = node->as.interpolated.parts;
            size_t n = array_length(parts);

            if (n == 0) {
                int k = function_add_const(cg->fn, const_string(string_new_len("", 0)));
                emit(cg, INSTR_ABX(OP_LOADK, dest, k));
                break;
            }

            /* Room for the literal parts up front, so the common
               "text ${x} text" shape never grows the buffer. The capacity
               field is 8 bits; a longer result grows as it is appended. */
            int estimate = 0;
            for (size_t i = 0; i < n; i++) {
                ASTNode *part = *(ASTNode **)array_get(parts, i);
                if (part->kind == AST_STRING_LITERAL) estimate += (int)part->as.literal.len;
            }
            if (estimate > 255) estimate = 255;

            /* The `add` natives take the C-layout block, `{ byte[] buf;
               <part>; }`: the part sits right after the builder's pointer
               slot, converted to the native's parameter type. */
            size_t saved = cg->next_off;
            size_t builder = native_regs(cg, VSLOT + VSLOT);
            /* The scratch builder is shared and not reentrant: a part that
               calls an OBY function can re-enter an interpolation and wipe
               what this one has built, so such a part gets a fresh builder. */
            bool scratch_ok = cg->interp_depth == 0;
            for (size_t i = 0; scratch_ok && i < n; i++) {
                if (expr_has_call(*(ASTNode **)array_get(parts, i))) scratch_ok = false;
            }
            if (scratch_ok) {
                int scratch_id = backend_native(cg, "str_buf_scratch");
                /* The scratch builder is execution-local and reused: never
                   pooled (N = 0). */
                emit_abc(cg, OP_CALLNATIVE, builder, scratch_id, 0);
            } else {
                emit_abc(cg, OP_NEWARRAY, builder, 1, estimate);
            }
            cg->interp_depth++;
            for (size_t i = 0; i < n; i++) {
                ASTNode *part = *(ASTNode **)array_get(parts, i);
                int k = kind_of(part->type);
                int add = add_any_id;
                Type *want = part->type;
                if (part->type && part->type->kind == TYPE_STRING) {
                    /* The builder copies the bytes: the part is read, never
                       stored. */
                    gen_expr_owned(cg, part, builder + VSLOT, true);
                    add = add_str_id;
                } else if (k == KIND_TAGGED) {
                    gen_expr_owned(cg, part, builder + VSLOT, true);
                } else {
                    want = cg->sema->types.int64_type;
                    if (k == KIND_UINT32) {
                        add = add_uint32_id;
                        want = cg->sema->types.uint_type;
                    } else if (k == KIND_UINT64) {
                        add = add_uint64_id;
                        want = cg->sema->types.uint64_type;
                    } else if (k == KIND_FLOAT32 || k == KIND_FLOAT64) {
                        add = add_float_id;
                        want = cg->sema->types.double_type;
                    } else {
                        add = add_int_id;
                    }
                    gen_expr_as_owned(cg, part, builder + VSLOT, want, true);
                }
                /* The add natives return the builder itself, so the call is
                   never pooled (N = 0); C is the block size. */
                emit_n(cg, OP_CALLNATIVE, builder, add,
                                    (VSLOT + type_size(want)), 0);
            }
            cg->interp_depth--;
            emit_n(cg, OP_CALLNATIVE, builder, build_id, VSLOT,
                                own_kind(cg, dest, node->type));
            if (builder != dest) emit_abc(cg, OP_MOVE, dest, builder, 0);
            release_regs(cg, saved, cg->next_off);
            cg->next_off = saved;
            break;
        }

        default:
            emit_abc(cg, OP_LOADNIL, dest, 0, 0);
            break;
    }
}

static void gen_expr_to(Codegen *cg, ASTNode *node, size_t dest) {
    release_regs(cg, dest, dest + node_size(node));
    gen_expr_raw(cg, node, dest);
    if (node && node->sema.produces_owner) {
        (void)drop_type(cg, node->type);
        if (node->sema.ownership_kind == VALUE_OWNED) track_owner(cg, dest, node->type);
    }
}

static size_t gen_expr(Codegen *cg, ASTNode *node) {
    size_t r = reg_alloc(cg, node_size(node));
    /* The value is discarded here: nothing can store it. */
    gen_expr_owned(cg, node, r, true);
    return r;
}

/* ------------------------------------------------------------------ */
/* Functions                                                          */
/* ------------------------------------------------------------------ */

static Function *gen_function(Codegen *cg, ASTNode *func, const char *name) {
    for (size_t i = 0; i < array_length(cg->fn_cache); i++) {
        FnCacheEntry *e = (FnCacheEntry *)array_get(cg->fn_cache, i);
        if (e->node == func) return e->fn;
    }
    Function *fn = function_new(name);
    fn->schema = cg->schema;
    fn->result_bytes = func->type ? type_size(func->type->ret) : 0;
    fn->result_drop = func->type ? drop_type(cg, func->type->ret) : DROP_NONE;
    array_push(cg->functions, &fn);
    FnCacheEntry entry = { func, fn };
    array_push(cg->fn_cache, &entry);   /* before the body: a self-constructing body finds this entry */
    FunctionConcurrency *contract = &fn->concurrency;
    contract->checked = concurrency_callable_implementation(cg->sema, func) != NULL;
    if (contract->checked) {
        contract->effects = func->sema.concurrency_effects;
        contract->body_effects = func->sema.concurrency_body_effects;
        contract->capture_effects = func->sema.concurrency_capture_effects;
        contract->calls_native = func->sema.concurrency_calls_native;
        contract->result_transfer = concurrency_transfer_requirements(func->type->ret);
        contract->scoped_borrows = concurrency_scoped_borrows(cg->sema, func);
        size_t count = func->type->param_count;
        contract->parameters = count ? calloc(count, sizeof *contract->parameters) : NULL;
        size_t captures = array_length(func->sema.upvalues);
        contract->captures = captures ? calloc(captures, sizeof *contract->captures) : NULL;
        if ((count && !contract->parameters) || (captures && !contract->captures)) {
            diag_error(cg->diag, func->token, "out of memory retaining concurrency contracts");
            cg->sema->had_error = true;
            contract->checked = false;
            return fn;
        } else {
            size_t offset = 0;
            for (size_t i = 0; i < count; i++) {
                size_t size = type_size(func->type->params[i]);
                Type *parameter_type = func->type->params[i];
                Type *referent = parameter_type->referent;
                contract->parameters[i] = (FunctionParameter){.offset = (uint32_t)offset, .size = (uint32_t)size,
                    .transfer = concurrency_transfer_requirements(parameter_type),
                    .loans = concurrency_parameter_effects(cg->sema, func, i),
                    .drop = drop_type(cg, parameter_type), .moves = type_param_moves(func->type, i),
                    .scoped_loans = concurrency_scoped_parameter_effects(cg->sema, func, i),
                    .borrow_size = referent ? (uint32_t)type_size(referent) : 0,
                    .borrow_transfer = referent ? concurrency_transfer_requirements(referent) : 0,
                    .borrow_drop = referent ? drop_type(cg, referent) : DROP_NONE,
                    .borrow_indirect = type_is_storage_reference(parameter_type)};
                offset += size;
            }
            for (size_t i = 0; i < captures; i++) {
                Symbol *symbol = *(Symbol **)array_get(func->sema.upvalues, i);
                contract->captures[i].transfer = concurrency_transfer_requirements(symbol->type);
                contract->captures[i].drop = drop_type(cg, symbol->type);
                for (size_t j = 0; j < array_length(func->as.func.move_captures); j++)
                    if ((*(ASTNode **)array_get(func->as.func.move_captures, j))->sym == symbol)
                        contract->captures[i].moves = true;
            }
        }
    }

    /* Captured state: give each upvalue a fixed byte range so the body (and the
       creation site) can agree on where it lives. */
    Array *ups = func->sema.upvalues;
    size_t nup = ups ? array_length(ups) : 0;
    if (nup) {
        fn->up_off = (size_t *)malloc(sizeof(size_t) * nup);
        fn->up_size = (size_t *)malloc(sizeof(size_t) * nup);
        if (!fn->up_off || !fn->up_size) {
            diag_error(cg->diag, func->token, "out of memory retaining capture layout");
            cg->sema->had_error = true;
            return fn;
        }
        if (fn->up_off && fn->up_size) {
            size_t o = 0;
            for (size_t i = 0; i < nup; i++) {
                Symbol *u = *(Symbol **)array_get(ups, i);
                if (u->address_taken) {
                    size_t align = type_align(u->type);
                    o = (o + align - 1) & ~(align - 1);
                }
                fn->up_off[i] = o;
                fn->up_size[i] = type_size(u->type);
                o += fn->up_size[i];
            }
            fn->up_count = nup;
            fn->up_total = o;
        }
    }

    if (array_length(func->as.func.move_captures)) {
        uint32_t layout = drop_schema_add(cg->schema, OBJ_OBJECT);
        Array *fields = array_new(sizeof(DropField));
        for (size_t i = 0; i < array_length(func->as.func.move_captures); i++) {
            ASTNode *capture = *(ASTNode **)array_get(func->as.func.move_captures, i);
            for (size_t j = 0; j < nup; j++) {
                Symbol *symbol = *(Symbol **)array_get(ups, j);
                if (symbol != capture->sym || !type_owns_value(symbol->type)) continue;
                DropField field = {fn->up_off[j], drop_type(cg, symbol->type)};
                array_push(fields, &field);
            }
        }
        if (fields->length && layout != DROP_NONE) {
            size_t bytes = fields->length * sizeof(DropField);
            cg->schema->types[layout].fields = malloc(bytes);
            if (cg->schema->types[layout].fields) {
                memcpy(cg->schema->types[layout].fields, fields->buffer, bytes);
                cg->schema->types[layout].field_count = fields->length;
                fn->capture_drop = layout;
            }
        }
        array_destroy(fields);
    }

    Function *saved_fn = cg->fn;
    Type *saved_ret = cg->ret_type;
    size_t saved_next = cg->next_off;
    size_t saved_frame = cg->frame_size;
    size_t saved_locals = array_length(cg->locals);
    size_t saved_base = cg->locals_base;
    size_t saved_spill_count = cg->spill_count;
    size_t saved_parameter_end = cg->parameter_end;
    cg->parameter_end = 0;
    cg->spill_count = 0;
    size_t saved_owned_base = cg->owned_base;
    size_t saved_scope_depth = cg->scope_depth;
    cg->scope_depth = 0;
    Array *saved_caps = cg->caps;
    size_t saved_obj = cg->default_obj_off;
    size_t saved_made_local = cg->made_local;
    bool saved_arena_ok = cg->arena_ok;
    CallResultContents saved_contents = cg->own_literal_children;

    cg->fn = fn;
    cg->caps = ups;
    cg->locals_base = saved_locals;
    cg->owned_base = array_length(cg->owned);
    cg->ret_type = (func->type && func->type->kind == TYPE_FUNC) ? func->type->ret : NULL;
    cg->next_off = 0;
    cg->frame_size = 0;
    cg->arena_ok = false;
    cg->made_local = NO_REG;
    cg->own_literal_children = CALL_RESULT_DEFAULT;
    /* The object under construction belongs to the enclosing frame's
       registers, which this body cannot address. */
    cg->default_obj_off = NO_REG;

    Array *params = func->as.func.params;
    int nparams = (int)array_length(params);
    fn->param_count = nparams;
    for (int i = 0; i < nparams; i++) {
        ASTNode *p = *(ASTNode **)array_get(params, i);
        size_t r = reg_alloc(cg, node_size(p));
        if (p->sym) local_set(cg, p->sym, r);

    }

    cg->parameter_end = cg->next_off;
    fn->parameter_bytes = cg->parameter_end;
    for (int i = 0; i < nparams; i++) {
        ASTNode *parameter = *(ASTNode **)array_get(params, (size_t)i);
        if (parameter->sym && parameter->sym->address_taken) {
            size_t incoming = local_get(cg, parameter->sym);
            size_t aligned = aligned_local(cg, parameter->type);
            emit_n(cg, OP_MOVEN, aligned, incoming, 0, node_size(parameter));
            local_set(cg, parameter->sym, aligned);
        }
    }
    for (int i = 0; i < nparams; i++) {
        ASTNode *parameter = *(ASTNode **)array_get(params, (size_t)i);
        if (type_param_moves(func->type, (size_t)i))
            track_owner(cg, local_get(cg, parameter->sym), parameter->type);
    }
    gen_stmt(cg, func->as.func.body);
    drop_owned(cg, cg->owned_base);
    array_set_length(cg->owned, cg->owned_base);
    emit_abc(cg, OP_RETURN, 0, 0, 0);
    finish_spills(cg);
    fn->frame_size = cg->frame_size;
    cg->spill_count = saved_spill_count;
    cg->parameter_end = saved_parameter_end;

    cg->fn = saved_fn;
    cg->ret_type = saved_ret;
    cg->caps = saved_caps;
    cg->locals_base = saved_base;
    cg->owned_base = saved_owned_base;
    cg->scope_depth = saved_scope_depth;
    cg->next_off = saved_next;
    cg->frame_size = saved_frame;
    cg->default_obj_off = saved_obj;
    cg->made_local = saved_made_local;
    cg->arena_ok = saved_arena_ok;
    cg->own_literal_children = saved_contents;
    while (array_length(cg->locals) > saved_locals) array_pop(cg->locals, NULL);

    return fn;
}

/* ------------------------------------------------------------------ */
/* Statements                                                         */
/* ------------------------------------------------------------------ */

static void gen_assign(Codegen *cg, Symbol *sym, Type *owner, ASTNode *value) {
    Type *type = sym ? sym->type : NULL;
    size_t size = type_size(type);
    if (!sym) { gen_expr(cg, value); reg_free(cg, node_size(value)); return; }
    if (value && value->kind == AST_FUNC_LITERAL) cg->fn_name = sym->name;
    if (sym->is_global) {
        size_t reg = reg_alloc(cg, size);
        gen_expr_as_owned(cg, value, reg, type, false);
        if (type_is_tagged(type))
            emit_n(cg, OP_SETGLOBAL_TAGGED, reg, sym->slot, type_owns_value(type) ? drop_type(cg, type) : DROP_NONE, type_owns_value(type) && !sym->manual_binding);
        else emit_bxn(cg, OP_SETGLOBAL, reg, sym->slot, size);
        if (type_owns_value(type)) { global_drop(cg, sym); handoff(cg, value, reg); }
        reg_free(cg, size);
    } else {
        size_t reg = local_get(cg, sym);
        bool existing = reg != NO_REG;
        if (!existing) { reg = sym->address_taken ? aligned_local(cg, type) : reg_alloc(cg, size); local_set(cg, sym, reg); }
        size_t flag = owner_flag(cg, sym);
        if (!existing) set_flag(cg, flag, false);
        if (existing && type_owns_value(type) && sym->owning_binding) {
            if (value->kind == AST_PATH && value->sym == sym && array_length(value->as.path.parts) == 1) return;
            size_t incoming = reg_alloc(cg, size);
            gen_expr_as_owned(cg, value, incoming, type, false);
            Owner *old = owner_at(cg, reg);
            if (old) close_owner(cg, old);
            handoff(cg, value, incoming);
            emit_abc(cg, OP_MOVE, reg, incoming, 0);
            if (!sym->manual_binding) track_owner(cg, reg, type);
            reg_free(cg, size);
        } else {
            gen_expr_as_owned(cg, value, reg, type, false);
            if (sym->owning_binding && value->sema.ownership_kind == VALUE_SHARED) track_owner(cg, reg, type);
        }
    }
    (void)owner;
}

/* The `::name = value` statics of a checked type body (`{}` literals emit
   theirs inline; see `AST_TABLE_LITERAL`). `owner` is the type the body
   belongs to, which is what names a `::new` function (`vec2i::new`). */
static void gen_enum_def(Codegen *cg, ASTNode *node);

static void gen_type_statics(Codegen *cg, Type *owner, ASTNode *body) {
    if (!body || body->kind != AST_TABLE_LITERAL) return;
    Array *fields = body->as.table.fields;
    for (size_t i = 0; i < array_length(fields); i++) {
        ASTNode *field = *(ASTNode **)array_get(fields, i);
        if (field && field->kind == AST_ENUM_DEF) gen_enum_def(cg, field);
        if (field && field->kind == AST_MEMBER_ASSIGN && field->as.member_assign.is_static &&
            !(field->sym && field->sym->is_generic))
            gen_assign(cg, field->sym, owner, field->as.member_assign.value);
        /* A generic method's instantiations own the globals their calls load. */
        ASTNode *fv = (field && field->kind == AST_ASSIGN) ? field->as.assign.value
                       : (field && field->kind == AST_BIND) ? field->as.bind.value
                       : (field && field->kind == AST_MEMBER_ASSIGN)
                             ? field->as.member_assign.value
                             : NULL;
        if (fv && fv->kind == AST_FUNC_LITERAL && fv->sema.insts) {
            for (size_t k = 0; k < array_length(fv->sema.insts); k++) {
                ASTNode *clone = *(ASTNode **)array_get(fv->sema.insts, k);
                if (clone && clone->sym && clone->sym->is_global)
                    gen_assign(cg, clone->sym, NULL, clone);
            }
        }
    }
}

/* A generic function's declaration: one function value per instantiation, each
   stored in the instantiation's own global. */
static void gen_func_insts(Codegen *cg, ASTNode *decl) {
    if (!decl || !decl->sema.insts) return;
    for (size_t i = 0; i < array_length(decl->sema.insts); i++) {
        ASTNode *clone = *(ASTNode **)array_get(decl->sema.insts, i);
        if (clone && clone->sym && clone->sym->is_global)
            gen_assign(cg, clone->sym, NULL, clone);
    }
}

static void gen_type_def(Codegen *cg, ASTNode *node) {
    Type *t = node->type;
    if (t && t->is_template) {
        /* A template's own body is unchecked (it has no members); each of its
           instances has a checked clone, whose statics â€” the constructor among
           them â€” are emitted here, once. */
        if (!t->instances) return;
        for (size_t i = 0; i < array_length(t->instances); i++) {
            Type *inst = *(Type **)array_get(t->instances, i);
            if (inst && inst->inst_body) gen_type_statics(cg, inst, inst->inst_body);
        }
        return;
    }
    gen_type_statics(cg, t, node->as.type_def.body);
}

/* A non-constant enum item (`A = uint(1)`) is a static: its initializer is
   emitted in declaration order, like a `type { ... }` body's statics.
   Constant items are compile-time values and have no storage. */
static void gen_enum_def(Codegen *cg, ASTNode *node) {
    Type *et = node->type;
    if (!et || !et->members) return;
    Array *items = node->as.enum_def.items;
    for (size_t i = 0; i < array_length(items); i++) {
        EnumItem *item = (EnumItem *)array_get(items, i);
        if (!item || !item->name) continue;
        Symbol *sym = scope_lookup_local(et->members, item->name);
        if (sym && sym->init && !sym->has_const) gen_assign(cg, sym, et, sym->init);
    }
}

static void drop_owned(Codegen *cg, size_t base) {
    for (size_t i = cg->owned->length; i > base; i--)
        close_owner(cg, array_get(cg->owned, i - 1));
}

static void remember_owner(Codegen *cg, Symbol *sym) {
    (void)cg; (void)sym;
}

/* Skip checkpoints for scalar arithmetic and other expressions that cannot
   allocate an arena value. A function literal's body runs in a separate frame. */


/* A named scalar store cannot retain an arena reference through its result.
   Mark only these complete assignments so an enclosing expression (such as
   a switch scrutinee) and child calls keep their own live temporary storage. */
static void gen_binding_store(Codegen *cg, Symbol *sym, ASTNode *value) {
    gen_assign(cg, sym, NULL, value);
}

typedef struct { size_t reg, size; int kind; } Condition;
static Condition gen_condition(Codegen *cg, ASTNode *node) {
    size_t begin = cg->owned->length;
    Condition condition = {.size = node_size(node), .kind = kind_of(node->type)};
    if (condition.kind == KIND_TAGGED && type_is_tagged(node->type)) {
        condition.size = type_size(cg->sema->types.int_type);
        condition.kind = KIND_INT32;
        condition.reg = reg_alloc(cg, condition.size);
        size_t pointer = reg_alloc(cg, VSLOT);
        gen_expr_to(cg, node, pointer);
        emit_n(cg, OP_NOT, condition.reg, pointer, 0, KIND_TAGGED);
        emit_n(cg, OP_NOT, condition.reg, condition.reg, 0, KIND_INT32);
        reg_free(cg, VSLOT);
    } else {
        condition.reg = reg_alloc(cg, condition.size);
        gen_expr_to(cg, node, condition.reg);
    }
    close_temporaries(cg, begin);
    return condition;
}

static void gen_stmt_raw(Codegen *cg, ASTNode *node) {
    if (!node) return;

    switch (node->kind) {
        case AST_ASSIGN: {
            ASTNode *target = node->as.assign.target;
            if (target && target->kind == AST_INDEX) {
                Type *tt = target->as.index.target ? target->as.index.target->type : NULL;
                if (tt && tt->kind == TYPE_PACKED && tt->count > 0) {
                    Type *et = tt->base;
                    size_t size = type_size(et);
                    size_t val = reg_alloc(cg, size);
                    gen_expr_as(cg, node->as.assign.value, val, et);
                    size_t off = (size_t)target->sema.const_index * size;
                    gen_packed_sub_store(cg, target->as.index.target, off, val, size);
                    reg_free(cg, size);
                    break;
                }
                if (tt && tt->kind == TYPE_ARRAY) {
                    Type *et = tt->base;
                    size_t size = type_size(et);
                    size_t saved = cg->next_off;
                    size_t arr = reg_alloc(cg, VSLOT);
                    gen_expr_owned(cg, target->as.index.target, arr, true);
                    size_t idx = reg_alloc(cg, type_size(cg->sema->types.int_type));
                    gen_expr_as(cg, target->as.index.index, idx, cg->sema->types.int_type);
                    size_t val = reg_alloc(cg, size);
                    ASTNode *value = node->as.assign.value;
                    bool through_field = node->sema.owned_array_field != NULL;
                    CallResultContents adopt = gen_aggregate_input(cg, value, val, et,
                        through_field ? CALL_RESULT_OWN_CONTENTS : scoped_contents(node->sema.mutated_slots));
                    /* A store whose ownership was checked (fresh or `move`) is
                       a transfer, whoever owns the array. */
                    bool checked = through_field || adopt != CALL_RESULT_DEFAULT;
                    emit_n(cg, OP_SETINDEX, arr, idx, val, checked);
                    gen_slot_adoption(cg, value, et, arr, val, idx,
                                      ADOPT_ELEMENT | (through_field ? ADOPT_INTO_OWNED_FIELD : 0), adopt);
                    release_regs(cg, saved, cg->next_off);
    cg->next_off = saved;
                    break;
                }
                /* Not an indexable target: evaluate and discard. */
                gen_expr(cg, node->as.assign.value);
                reg_free(cg, node_size(node->as.assign.value));
                break;
            }
            if (node->as.assign.value && node->as.assign.value->kind == AST_FUNC_LITERAL &&
                node->as.assign.value->as.func.type_params) {
                /* A generic function: one function value per instantiation. */
                gen_func_insts(cg, node->as.assign.value);
                break;
            }
            gen_binding_store(cg, node->sym, node->as.assign.value);
            if (node->as.assign.is_declaration) remember_owner(cg, node->sym);
            break;
        }

        case AST_BIND:
            gen_binding_store(cg, node->sym, node->as.bind.value);
            remember_owner(cg, node->sym);
            break;

        case AST_MEMBER_ASSIGN: {
            Symbol *sym = node->sym;
            if (sym && sym->is_method && !sym->is_global && node->as.member_assign.is_declaration &&
                node->as.member_assign.target && node->as.member_assign.target->sym &&
                node->as.member_assign.target->sym->kind == SYM_TYPE) break;
            if (sym && sym->is_global) {
                gen_assign(cg, sym, node->as.member_assign.target
                                        ? node->as.member_assign.target->type : NULL,
                           node->as.member_assign.value);
                break;
            }
            ASTNode *target = node->as.member_assign.target;
            Type *owner = target ? target->type : NULL;
            if (type_is_storage_reference(owner) && sym) {
                size_t saved = cg->next_off;
                size_t pointer = reg_alloc(cg, VSLOT);
                size_t value = reg_alloc(cg, type_size(sym->type));
                gen_expr_to(cg, target, pointer);
                gen_expr_as(cg, node->as.member_assign.value, value, sym->type);
                size_t address = reg_alloc(cg, VSLOT);
                gen_reference_member_address(cg, pointer, owner, sym, address);
                emit_n(cg, OP_STOREREF, address, value, 0, type_size(sym->type));
                release_regs(cg, saved, cg->next_off);
                cg->next_off = saved;
                break;
            }
            if (owner && owner->kind == TYPE_PACKED && owner->count > 0 && sym) {
                Type *mt = sym->type;
                size_t size = type_size(mt);
                size_t val = reg_alloc(cg, size);
                gen_expr_as(cg, node->as.member_assign.value, val, mt);
                size_t off = type_packed_member_offset(owner, sym);
                gen_packed_sub_store(cg, target, off, val, size);
                reg_free(cg, size);
                break;
            }
            Type *ft = sym ? sym->type : NULL;
            size_t obj = reg_alloc(cg, VSLOT);
            gen_expr_owned(cg, target, obj, true);
            size_t val = reg_alloc(cg, type_size(ft));
            Symbol *root = node->sema.mutated_slots;
            /* A fresh value stored into a scoped-owned object adopts into the
               field, whatever built the object and whether or not it is
               returned: the contents negotiation governs the object's
               EXISTING contents, not this store. */
            bool scoped_dest = root && (root->is_receiver ||
                (root->is_owned && !root->ownership_escapes &&
                 (!root->ownership_callee || root->ownership_callee->returns_owned)));
            CallResultContents own_fields = scoped_dest ? CALL_RESULT_OWN_CONTENTS
                                                        : CALL_RESULT_DEFAULT;
            ASTNode *value = node->as.member_assign.value;
            CallResultContents adopt = gen_aggregate_input(cg, value, val, ft, own_fields);
            emit_n(cg, OP_SETFIELD, obj, sym ? sym->slot : 0, val,
                                type_size(ft));
            /* A lazy creation (`self.items = []`) establishes the field's
               stable array identity, exactly like the `[]` default does. */
            int field_mode = sym && sym->owns_array_field && sym->type->kind == TYPE_ARRAY
                ? ADOPT_PERSISTENT_FIELD |
                  (type_is_tagged(sym->type->base) ? ADOPT_FIELD_OWNS_ELEMENTS : 0)
                : 0;
            gen_slot_adoption(cg, value, ft, obj, val, sym->slot, ADOPT_FIELD | field_mode, adopt);
            reg_free(cg, VSLOT + type_size(ft));
            break;
        }

        case AST_RETURN: {
            ASTNode *value = node->as.ret.value;
            if (value) {
                Type *rt = cg->ret_type;
                size_t size = type_size(rt);
                size_t r = reg_alloc(cg, size);
                /* A String result may live in the callee's arena: the VM keeps
                   it when the caller's slot is arena too, and copies it to the
                   heap otherwise (a string copy is invisible â€” strings compare
                   by content). Any other kind must be heap from the start. */
                gen_expr_as_owned(cg, value, r, rt, false);
                if (type_owns_value(rt)) handoff(cg, value, r);
                return_cleanup(cg);
                /* N tells the VM the result is tagged: it promotes the value
                   or carries it into the caller's region. */
                emit_n(cg, OP_RETURN, r, size, 0,
                                    type_is_tagged(rt) ? 1 : 0);
                reg_free(cg, size);
            } else {
                return_cleanup(cg);
                emit_abc(cg, OP_RETURN, 0, 0, 0);
            }
            break;
        }

        case AST_IF: {
            ASTNode *c = node->as.if_stmt.cond;
            if (c->sema.policy_constant) {
                gen_stmt(cg, strcmp(c->as.literal.value, "0") ? node->as.if_stmt.then_branch : node->as.if_stmt.else_branch);
                break;
            }
            Condition condition = gen_condition(cg, c);
            emit_n(cg, OP_TEST, condition.reg, 0, 0, condition.kind);
            int j_else = emit_jump(cg, OP_JMP, 0);
            reg_free(cg, condition.size);
            gen_stmt(cg, node->as.if_stmt.then_branch);
            if (node->as.if_stmt.else_branch) {
                int j_end = emit_jump(cg, OP_JMP, 0);
                patch_jump(cg, j_else);
                gen_stmt(cg, node->as.if_stmt.else_branch);
                patch_jump(cg, j_end);
            } else {
                patch_jump(cg, j_else);
            }
            break;
        }

        case AST_WHILE: {
            /* The loop head reclaims the frame's temporaries: it dominates the
               back-edge and every `continue`. */
            int start = (int)cg->fn->code_len;

            ASTNode *c = node->as.while_stmt.cond;
            Condition condition = gen_condition(cg, c);
            emit_n(cg, OP_TEST, condition.reg, 0, 0, condition.kind);
            int j_end = emit_jump(cg, OP_JMP, 0);
            reg_free(cg, condition.size);

            LoopEntry entry;
            entry.start = start;
            entry.owned_base = cg->scope_depth;
            entry.forward = false;
            entry.breaks = array_new(sizeof(int));
            entry.continues = NULL;
            array_push(cg->loops, &entry);

            gen_stmt(cg, node->as.while_stmt.body);

            int j_back = emit_jump(cg, OP_JMP, 0);
            cg->fn->code[j_back] = INSTR_ABX(OP_JMP, 0, (uint32_t)(start - j_back - 1));

            /* `break` leaves the loop: patch those jumps past the back-edge. */
            LoopEntry *cur = (LoopEntry *)array_back(cg->loops);
            for (size_t i = 0; i < array_length(cur->breaks); i++)
                patch_jump(cg, *(int *)array_get(cur->breaks, i));
            array_destroy(cur->breaks);   /* `continues` stays NULL for `while` */
            array_pop(cg->loops, NULL);

            patch_jump(cg, j_end);
            break;
        }

        case AST_FOR: {

            cg->scope_depth++;
            gen_stmt(cg, node->as.for_stmt.init);

            int cond_pos = (int)cg->fn->code_len;

            ASTNode *c = node->as.for_stmt.cond;
            /* An empty condition (`for (;;)`) has no test and no exit jump:
               the loop only leaves through `break` (Decision 5). */
            int j_end = -1;
            if (c) {
                Condition condition = gen_condition(cg, c);
                emit_n(cg, OP_TEST, condition.reg, 0, 0, condition.kind);
                j_end = emit_jump(cg, OP_JMP, 0);
                reg_free(cg, condition.size);
            }

            LoopEntry entry;
            entry.start = cond_pos;
            entry.owned_base = cg->scope_depth;
            entry.forward = true;
            entry.breaks = array_new(sizeof(int));
            entry.continues = array_new(sizeof(int));
            array_push(cg->loops, &entry);

            gen_stmt(cg, node->as.for_stmt.body);

            /* `continue` targets the step, which starts here. */
            int step_pos = (int)cg->fn->code_len;
            gen_stmt(cg, node->as.for_stmt.step);

            int j_back = emit_jump(cg, OP_JMP, 0);
            cg->fn->code[j_back] = INSTR_ABX(OP_JMP, 0, (uint32_t)(cond_pos - j_back - 1));

            LoopEntry *cur = (LoopEntry *)array_back(cg->loops);
            for (size_t i = 0; i < array_length(cur->continues); i++) {
                int at = *(int *)array_get(cur->continues, i);
                cg->fn->code[at] = INSTR_ABX(OP_JMP, 0, (uint32_t)(step_pos - at - 1));
            }
            for (size_t i = 0; i < array_length(cur->breaks); i++)
                patch_jump(cg, *(int *)array_get(cur->breaks, i));
            array_destroy(cur->continues);
            array_destroy(cur->breaks);
            array_pop(cg->loops, NULL);

            if (j_end >= 0) patch_jump(cg, j_end);
            end_scope(cg, cg->scope_depth);
            cg->scope_depth--;

            break;
        }

        case AST_BREAK: {
            LoopEntry *cur = array_length(cg->loops)
                                 ? (LoopEntry *)array_back(cg->loops) : NULL;
            if (!cur) break;   /* sema reported it */
            drop_scopes(cg, cur->owned_base);
            int at = emit_jump(cg, OP_JMP, 0);
            array_push(cur->breaks, &at);
            break;
        }

        case AST_SWITCH: {
            ASTNode *expr = node->as.switch_stmt.expr;
            Array *cases = node->as.switch_stmt.cases;
            Array *ends = array_new(sizeof(int));
            Type *it = cg->sema->types.int_type;

            /* One type for the whole switch: the scrutinee's own type for
               tagged values, the widest for packed ones. The scrutinee is
               evaluated once. */
            Type *ct = expr ? expr->type : NULL;
            for (size_t i = 0; i < array_length(cases); i++) {
                ASTNode *c = *(ASTNode **)array_get(cases, i);
                ASTNode *v = c->as.case_stmt.value;
                ct = common_type(ct, v ? v->type : NULL);
                if (c->as.case_stmt.range_hi)
                    ct = common_type(ct, c->as.case_stmt.range_hi->type);
            }
            size_t csize = type_size(ct);
            size_t sv = reg_alloc(cg, csize);
            /* A case that compares through the type's `::==` passes the
               scrutinee to an OBY function, which may store it. */
            bool cmp_call = false;
            for (size_t i = 0; i < array_length(cases); i++) {
                ASTNode *c = *(ASTNode **)array_get(cases, i);
                if (c->sym) cmp_call = true;
            }
            gen_expr_as_owned(cg, expr, sv, ct, !cmp_call);
            int kind = kind_of(ct);
            bool packed = ct && ct->kind == TYPE_PACKED && ct->count > 0;

            for (size_t i = 0; i < array_length(cases); i++) {
                ASTNode *c = *(ASTNode **)array_get(cases, i);
                ASTNode *v = c->as.case_stmt.value;
                /* Every failing check jumps past the body, to the next case. */
                Array *misses = array_new(sizeof(int));
                ASTNode *hi = c->as.case_stmt.range_hi;
                if (hi) {
                    /* Half-open `[lo, hi)`: match on `v >= lo` and `v < hi`. */
                    size_t lo = reg_alloc(cg, csize);
                    gen_expr_as_owned(cg, v, lo, ct, true);
                    size_t lower_ok = reg_alloc(cg, type_size(it));
                    emit_n(cg, OP_GE, lower_ok, sv, lo, kind);
                    jump_unless(cg, lower_ok, KIND_INT32, misses);
                    reg_free(cg, csize + type_size(it));

                    size_t ub = reg_alloc(cg, csize);
                    gen_expr_as_owned(cg, hi, ub, ct, true);
                    size_t upper_ok = reg_alloc(cg, type_size(it));
                    emit_n(cg, OP_LT, upper_ok, sv, ub, kind);
                    jump_unless(cg, upper_ok, KIND_INT32, misses);
                    reg_free(cg, csize + type_size(it));
                } else {
                    size_t cv = reg_alloc(cg, csize);
                    gen_expr_as_owned(cg, v, cv, ct, !c->sym);
                    if (c->sym) {
                        /* The type defines `::==`: compare through it, so a
                           switch case agrees with `==` (sema resolved it). */
                        size_t base = reg_alloc(cg, VSLOT);
                        size_t a0 = reg_alloc(cg, VSLOT);
                        size_t a1 = reg_alloc(cg, VSLOT);
                        gen_symbol_to(cg, c->sym, base);
                        emit_abc(cg, OP_MOVE, a0, sv, 0);
                        emit_abc(cg, OP_MOVE, a1, cv, 0);
                        emit_n(cg, OP_CALL, base, 2, CALL_RESULT_DEFAULT, OWN_DURABLE);
                        jump_unless(cg, base, KIND_INT32, misses);
                        reg_free(cg, VSLOT * 3);
                        reg_free(cg, csize);
                    } else {
                        size_t eq = reg_alloc(cg, type_size(it));
                        if (packed)
                            gen_packed_equal(cg, ct, eq, sv, cv);
                        else
                            emit_n(cg, OP_EQ, eq, sv, cv, kind);
                        jump_unless(cg, eq, KIND_INT32, misses);
                        /* Free only what this case allocated: the scrutinee's
                           slot is still in use. */
                        reg_free(cg, csize + type_size(it));
                    }
                }

                /* A guard is one more condition the case must satisfy. */
                ASTNode *g = c->as.case_stmt.guard;
                if (g) {
                    size_t cond = reg_alloc(cg, node_size(g));
                    gen_expr_owned(cg, g, cond, true);
                    jump_unless(cg, cond, kind_of(g->type), misses);
                    reg_free(cg, node_size(g));
                }

                gen_stmt(cg, c->as.case_stmt.body);
                int j_end = emit_jump(cg, OP_JMP, 0);
                array_push(ends, &j_end);
                for (size_t k = 0; k < array_length(misses); k++)
                    patch_jump(cg, *(int *)array_get(misses, k));
                array_destroy(misses);
            }
            gen_stmt(cg, node->as.switch_stmt.default_body);
            for (size_t i = 0; i < array_length(ends); i++)
                patch_jump(cg, *(int *)array_get(ends, i));
            array_destroy(ends);
            reg_free(cg, csize);
            break;
        }

        case AST_CONTINUE: {
            LoopEntry *cur = array_length(cg->loops)
                                 ? (LoopEntry *)array_back(cg->loops) : NULL;
            if (!cur) break;   /* sema reported it */
            drop_scopes(cg, cur->owned_base);
            if (cur->forward) {
                /* `for`: the step has not been emitted yet, so patch at the end. */
                int at = emit_jump(cg, OP_JMP, 0);
                array_push(cur->continues, &at);
            } else {
                /* `while`: jump back to the condition; the target is behind us,
                   so the offset is known now. */
                int j = emit_jump(cg, OP_JMP, 0);
                cg->fn->code[j] = INSTR_ABX(OP_JMP, 0, (uint32_t)(cur->start - j - 1));
            }
            break;
        }

        case AST_TYPE_DEF:
            gen_type_def(cg, node);
            break;

        case AST_BLOCK: {

            cg->scope_depth++;
            Array *stmts = node->as.block.stmts;
            for (size_t i = 0; i < array_length(stmts); i++)
                gen_stmt(cg, *(ASTNode **)array_get(stmts, i));
            end_scope(cg, cg->scope_depth);
            cg->scope_depth--;

            break;
        }

        case AST_PACKED_DEF:
            gen_type_statics(cg, node->type, node->as.packed_def.body);
            break;
        case AST_EXTERN_BLOCK:
            for (size_t i = 0; i < array_length(node->as.extern_block.declarations); i++)
                gen_stmt(cg, *(ASTNode **)array_get(node->as.extern_block.declarations, i));
            break;
        case AST_USE:
        case AST_EXTERN_DEF:
        case AST_TYPE_ALIAS:
            break;

        case AST_ENUM_DEF:
            gen_enum_def(cg, node);
            break;

        default: {
            size_t result = gen_expr(cg, node);
            if (symbol_owns_array_slots(node->sema.extracted_from))
                emit_abc(cg, OP_RELEASE, result, 1, 0);
            reg_free(cg, node_size(node));
            break;
        }
    }
}

static void gen_stmt(Codegen *cg, ASTNode *node) {
    if (node && node->sema.reference_store) {
        size_t saved = cg->next_off;
        size_t pointer = reg_alloc(cg, VSLOT);
        ASTNode *rhs;
        Type *reference;
        if (node->kind == AST_MEMBER_ASSIGN) {
            ASTNode member = {0};
            member.kind = AST_MEMBER_ACCESS;
            member.as.member_access.object = node->as.member_assign.target;
            member.as.member_access.member = node->as.member_assign.member;
            member.sym = node->sym;
            member.type = node->sym->type;
            gen_expr_to(cg, &member, pointer);
            reference = member.type;
            rhs = node->as.member_assign.value;
        } else {
            ASTNode *lhs = node->as.assign.target;
            if (lhs->kind == AST_PATH && !array_length(lhs->sema.syms) && lhs->sym)
                gen_symbol_to(cg, lhs->sym, pointer);
            else gen_expr_to(cg, lhs, pointer);
            reference = lhs->type;
            rhs = node->as.assign.value;
        }
        Type *target = reference->referent;
        size_t value = reg_alloc(cg, type_size(target));
        ASTNode *saved_source = cg->reference_source;
        size_t saved_slot = cg->reference_slot;
        cg->reference_source = node->sema.reference_compound_source;
        cg->reference_slot = pointer;
        gen_expr_as(cg, rhs, value, target);
        cg->reference_source = saved_source;
        cg->reference_slot = saved_slot;
        emit_n(cg, OP_STOREREF, pointer, value, 0, type_size(target));
        release_regs(cg, saved, cg->next_off);
        cg->next_off = saved;
        return;
    }

    size_t begin = cg->owned->length;
    gen_stmt_raw(cg, node);
    close_temporaries(cg, begin);
}

/* ------------------------------------------------------------------ */
/* Entry                                                              */
/* ------------------------------------------------------------------ */

/* Artifact import indices are local to this program, independent of the
   declaration catalog's order and any runtime registry. Keep only referenced imports. */
static NativeImports *program_imports(Codegen *cg) {
    size_t count = cg->sema->natives.count;
    bool *used = calloc(count ? count : 1, sizeof *used);
    uint32_t *indices = calloc(count ? count : 1, sizeof *indices);
    NativeDecl *declarations = calloc(count ? count : 1, sizeof *declarations);
    if (!used || !indices || !declarations) {
        free(used); free(indices); free(declarations); return NULL;
    }
    for (size_t i = 0; i < cg->functions->length; i++) {
        Function *fn = *(Function **)array_get(cg->functions, i);
        for (size_t j = 0; j < fn->code_len; j += opcode_words(OP_GET(fn->code[j])))
            if (OP_GET(fn->code[j]) == OP_CALLNATIVE && OP_B(fn->code[j]) < count)
                used[OP_B(fn->code[j])] = true;
    }
    size_t imported = 0;
    for (size_t i = 0; i < count; i++) if (used[i]) {
        indices[i] = (uint32_t)imported;
        declarations[imported++] = cg->sema->natives.items[i];
    }
    NativeCatalog catalog = {declarations, imported};
    NativeImports *imports = native_imports_copy(&catalog);
    if (imports) for (size_t i = 0; i < cg->functions->length; i++) {
        Function *fn = *(Function **)array_get(cg->functions, i);
        for (size_t j = 0; j < fn->code_len; j += opcode_words(OP_GET(fn->code[j]))) {
            Instruction ins = fn->code[j];
            if (OP_GET(ins) == OP_CALLNATIVE && OP_B(ins) < count)
                fn->code[j] = INSTR_ABCN(OP_CALLNATIVE, OP_A(ins), indices[OP_B(ins)], OP_C(ins), OP_N(ins));
        }
    }
    free(used); free(indices); free(declarations);
    return imports;
}

BytecodeProgram *bytecode_generate(Sema *sema, Arena *arena) {
    if (sema->global_size > UINT32_MAX) {
        diag_error(sema->diag,(Token){0},"bytecode global storage exceeds 4294967295 bytes"); return NULL;
    }
    if (sema->natives.count > UINT16_MAX) {
        diag_error(sema->diag, (Token){0}, "bytecode target supports at most 65535 native declarations");
        return NULL;
    }
    Arena *previous_arena = ob_arena();
    ob_set_arena(NULL);
    /* Same reason as `sema_init`: the struct is on the stack, so define every
       field before use rather than relying on what happens to be there. */
    Codegen cg;
    memset(&cg, 0, sizeof cg);
    cg.sema = sema;
    cg.arena = arena;
    cg.diag = sema->diag;
    cg.functions = array_new(sizeof(Function *));
    cg.locals = array_new(sizeof(Local));
    cg.owned = array_new(sizeof(Owner));
    cg.schema = drop_schema_new();
    cg.drop_types = array_new(sizeof(DropMapping));
    cg.owned_base = 0;
    cg.scope_depth = 0;
    cg.locals_base = 0;
    cg.made_local = NO_REG;
    cg.default_obj_off = NO_REG;
    cg.loops = array_new(sizeof(LoopEntry));
    cg.caps = NULL;
    cg.fn_cache = array_new(sizeof(FnCacheEntry));
    cg.thunks = array_new(sizeof(ThunkEntry));

    Function *main = function_new("main");
    main->schema = cg.schema;
    array_push(cg.functions, &main);
    cg.fn = main;
    cg.ret_type = NULL;
    cg.next_off = 0;
    cg.frame_size = 0;

    cg.scope_depth++;
    for (size_t i = 0; i < array_length(sema->programs); i++) {
        ProgramUnit *u = *(ProgramUnit **)array_get(sema->programs, i);
        Array *stmts = u->program->as.program.stmts;
        for (size_t j = 0; j < array_length(stmts); j++)
            gen_stmt(&cg, *(ASTNode **)array_get(stmts, j));
    }

    emit_abc(&cg, OP_HALT, 0, 0, 0);
    finish_spills(&cg);
    main->frame_size = cg.frame_size;

    /* The working arrays are done; `functions` is handed to the program. */
    array_destroy(cg.locals);
    array_destroy(cg.owned);
    array_destroy(cg.loops);
    array_destroy(cg.fn_cache);
    array_destroy(cg.thunks);
    array_destroy(cg.drop_types);

    BytecodeProgram *p = (BytecodeProgram *)calloc(1, sizeof(BytecodeProgram));
    if (!p) {
        for (size_t i = 0; i < array_length(cg.functions); i++) {
            Function *fn = *(Function **)array_get(cg.functions, i);
            function_free(fn); ob_free((Obj *)fn);
        }
        array_destroy(cg.functions);
        drop_schema_release(cg.schema);
        sema->had_error = true;
        diag_error(cg.diag, (Token){0}, "out of memory creating bytecode program");
        ob_set_arena(previous_arena);
        return NULL;
    }
    p->main = main;
    p->global_size = sema->global_size;
    p->functions = cg.functions;
    p->schema = cg.schema;
    p->imports = program_imports(&cg);
    for (size_t i = 0; i < array_length(p->functions); i++)
        (*(Function **)array_get(p->functions, i))->imports = p->imports;
    if (!p->imports) sema->had_error = true;
    for (size_t i = 0; i < array_length(p->functions); i++) {
        Function *fn = *(Function **)array_get(p->functions,i);
        for (size_t at = 0; at < fn->code_len; at += opcode_words(OP_GET(fn->code[at]))) {
            Instruction ins = fn->code[at];
            if (opcode_base(OP_GET(ins)) == OP_TEST && at + 1 < fn->code_len) {
                OpCode test = opcode_is_wide(OP_GET(fn->code[at+1])) ? OP_TEST_WIDE_SKIP : OP_TEST;
                fn->code[at] = INSTR_ABCN(test,OP_A(ins),OP_B(ins),OP_C(ins),OP_N(ins));
            }
        }
        if (fn->frame_size > 65536 || !bytecode_validate(fn->code,fn->code_len)) {
            if (!sema->had_error) diag_error(cg.diag,(Token){0},"invalid bytecode or function frame exceeds 65536 bytes");
            sema->had_error = true;
        }
    }
    if (sema->had_error) {
        bytecode_program_free(p);
        ob_set_arena(previous_arena);
        return NULL;
    }
    p->storage = bytecode_storage_create(p->functions->buffer, array_length(p->functions), p->global_size, p->schema, p->imports);
    if (!p->storage) {
        bytecode_program_free(p);
        sema->had_error = true;
        diag_error(cg.diag, (Token){0}, "out of memory retaining bytecode storage");
        ob_set_arena(previous_arena);
        return NULL;
    }
    ob_set_arena(previous_arena);
    return p;
}



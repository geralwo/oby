#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "vm/vm.h"
#include "vm/opcode.h"
#include "native/native.h"
#include "core/alloc_stats.h"
#include "core/array.h"
#include "core/closure.h"
#include "core/object.h"

/* ------------------------------------------------------------------ */
/* Helpers                                                            */
/* ------------------------------------------------------------------ */

/* `need` is a byte count. */
static bool stack_ensure(VM *vm, size_t need) {
    if (need <= vm->stack_cap) return true;
    size_t cap = vm->stack_cap ? vm->stack_cap : VM_STACK_INIT;
    while (cap < need) cap *= 2;
    uint8_t *p = (uint8_t *)realloc(vm->stack, cap);
    if (!p) return false;
    vm->stack = p;
    vm->stack_cap = cap;
    return true;
}

/* Equality of two tagged slots: null equals null, a String compares by
   content, and anything else by identity. Different kinds are never equal. */
static bool values_equal(const void *a, const void *b) {
    if (a == b) return true;
    if (!a || !b) return false;
    const Obj *x = (const Obj *)a, *y = (const Obj *)b;
    if (x->kind != y->kind) return false;
    if (x->kind == OBJ_STRING) return string_equal((const String *)a, (const String *)b);
    return false;
}

/* ------------------------------------------------------------------ */
/* Packed values                                                      */
/* ------------------------------------------------------------------ */

/* Bytes a packed kind occupies. */
static size_t kind_size(int kind) {
    switch (kind) {
        case KIND_BYTE:    return 1;
        case KIND_INT32:
        case KIND_UINT32:
        case KIND_FLOAT32: return 4;
        case KIND_INT64:
        case KIND_UINT64:
        case KIND_FLOAT64: return 8;
        default:           return sizeof(void *);
    }
}

/* The integer value of a packed slot, sign- or zero-extended. */
static int64_t read_int(int kind, const uint8_t *p) {
    switch (kind) {
        case KIND_BYTE:   return *(const uint8_t *)p;
        case KIND_INT32:  return *(const int32_t *)p;
        case KIND_UINT32: return *(const uint32_t *)p;
        case KIND_INT64:  return *(const int64_t *)p;
        case KIND_UINT64: return (int64_t)*(const uint64_t *)p;
        default:          return 0;
    }
}

/* Write `v` into `p` as a packed value of `kind`. */
static void write_int(int kind, uint8_t *p, int64_t v) {
    switch (kind) {
        case KIND_BYTE:   *(uint8_t *)p = (uint8_t)v; break;
        case KIND_INT32:  *(int32_t *)p = (int32_t)v; break;
        case KIND_UINT32: *(uint32_t *)p = (uint32_t)v; break;
        case KIND_INT64:  *(int64_t *)p = v; break;
        case KIND_UINT64: *(uint64_t *)p = (uint64_t)v; break;
        default: break;
    }
}

static double read_float(int kind, const uint8_t *p) {
    return kind == KIND_FLOAT64 ? *(const double *)p : *(const float *)p;
}

static void write_float(int kind, uint8_t *p, double v) {
    if (kind == KIND_FLOAT64) *(double *)p = v;
    else *(float *)p = (float)v;
}

/* Load constant `c` into `dst` as kind `kind`: a tagged constant's payload is
   the pointer itself, a numeric one is written at the slot's width. */
static void load_const(int kind, uint8_t *dst, const Const *c) {
    switch (kind) {
        case KIND_BYTE:    *(uint8_t *)dst = (uint8_t)c->as.i; break;
        case KIND_INT32:   *(int32_t *)dst = (int32_t)c->as.i; break;
        case KIND_UINT32:  *(uint32_t *)dst = (uint32_t)c->as.i; break;
        case KIND_FLOAT32: *(float *)dst = (float)c->as.f; break;
        case KIND_INT64:   *(int64_t *)dst = c->as.i; break;
        case KIND_UINT64:  *(uint64_t *)dst = (uint64_t)c->as.i; break;
        case KIND_FLOAT64: *(double *)dst = c->as.f; break;
        default:
            *(void **)dst = (c->kind == CONST_STRING) ? (void *)c->as.str
                                                      : (void *)c->as.fn;
            break;
    }
}

/* Convert a packed value at `src` (kind `from`) to kind `to` at `dst`. */
static void convert_value(int from, int to, uint8_t *dst, const uint8_t *src) {
    if (from == to) {
        memmove(dst, src, kind_size(from));
        return;
    }
    bool from_f = (from == KIND_FLOAT32 || from == KIND_FLOAT64);
    bool to_f = (to == KIND_FLOAT32 || to == KIND_FLOAT64);
    if (from_f || to_f) {
        double d = from_f ? read_float(from, src) : (double)read_int(from, src);
        if (to_f) write_float(to, dst, d);
        else write_int(to, dst, (int64_t)d);
    } else {
        write_int(to, dst, read_int(from, src));
    }
}

/* Truthiness of a raw packed value (or a tagged slot when kind is TAGGED). */
static bool raw_truthy(int kind, const uint8_t *p) {
    switch (kind) {
        case KIND_BYTE:    return *(const uint8_t *)p != 0;
        case KIND_INT32:   return *(const int32_t *)p != 0;
        case KIND_UINT32:  return *(const uint32_t *)p != 0;
        case KIND_FLOAT32: return *(const float *)p != 0.0f;
        case KIND_INT64:   return *(const int64_t *)p != 0;
        case KIND_UINT64:  return *(const uint64_t *)p != 0;
        case KIND_FLOAT64: return *(const double *)p != 0.0;
        default:           return *(void *const *)p != NULL;
    }
}

/* The result of a comparison opcode on two raw operands. */
static bool cmp_int(OpCode op, int64_t x, int64_t y) {
    switch (op) {
        case OP_EQ: return x == y;
        case OP_NE: return x != y;
        case OP_LT: return x < y;
        case OP_GT: return x > y;
        case OP_LE: return x <= y;
        default:    return x >= y;
    }
}

/* Unsigned comparison, for the unsigned kinds. */
static bool cmp_uint(OpCode op, uint64_t x, uint64_t y) {
    switch (op) {
        case OP_EQ: return x == y;
        case OP_NE: return x != y;
        case OP_LT: return x < y;
        case OP_GT: return x > y;
        case OP_LE: return x <= y;
        default:    return x >= y;
    }
}

static bool cmp_float(OpCode op, double x, double y) {
    switch (op) {
        case OP_EQ: return x == y;
        case OP_NE: return x != y;
        case OP_LT: return x < y;
        case OP_GT: return x > y;
        case OP_LE: return x <= y;
        default:    return x >= y;
    }
}

/* ------------------------------------------------------------------ */
/* The frame pool                                                     */
/* ------------------------------------------------------------------ */

/* A value the pool may own: not program-owned (a constant), not the reused
   interpolation builder, not a borrowed view, not arena memory, and not
   already tracked. */
static bool poolable(const Obj *o) {
    return o && !(o->flags & (OBJ_F_CONST | OBJ_F_SCRATCH | OBJ_F_READONLY |
                              OBJ_F_ARENA | OBJ_F_POOLED | OBJ_F_PROMOTED));
}

/* Append `o` to the pool and mark it frame-owned. A failed grow leaves it
   unpooled — the value is then script-owned, which is always safe. */
static bool pool_add(VM *vm, Obj *o, PoolKind kind) {
    if (vm->pool.count == vm->pool.cap) {
        size_t cap = vm->pool.cap ? vm->pool.cap * 2 : 64;
        PoolEntry *p = (PoolEntry *)realloc(vm->pool.entries, cap * sizeof(PoolEntry));
        if (!p) return false;
        vm->pool.entries = p;
        vm->pool.cap = cap;
    }
    o->flags |= OBJ_F_POOLED;
    o->flags &= ~OBJ_F_PROMOTED;
    vm->pool.entries[vm->pool.count].obj = o;
    vm->pool.entries[vm->pool.count].kind = (uint8_t)kind;
    vm->pool.count++;
    return true;
}

/* Free every entry above `base` that no durable store promoted. A promoted
   value is script-owned and skipped; the mark is the tombstone, so no scan is
   needed. Popping an entry clears the pooled mark: the object is no longer
   pool-tracked, so a later `ob_free` frees it directly. A loop head keeps the
   local entries (`locals_too` is false there): a local outlives the loop. */
static void pool_collect(VM *vm, size_t base, bool locals_too) {
    size_t w = base;
    for (size_t i = base; i < vm->pool.count; i++) {
        Obj *o = vm->pool.entries[i].obj;
        if (!locals_too && vm->pool.entries[i].kind == POOL_LOCAL) {
            vm->pool.entries[w++] = vm->pool.entries[i];
            continue;
        }
        bool promoted = (o->flags & OBJ_F_PROMOTED) != 0;
        o->flags &= ~OBJ_F_POOLED;
        if (promoted) continue;
#ifdef OBY_POOL_POISON
        /* Poison instead of freeing: the memory stays valid, so a read of a
           value the pool reclaimed shows up as wrong output (the suite's
           goldens catch it) rather than as a use-after-free. */
        memset((uint8_t *)o + sizeof(Obj), 0xDD, o->size);
        o->pad = 0xDEAD;
#else
        ob_free(o);
#endif
    }
    vm->pool.count = w;
}

/* Drop `o`'s entry from the region above `base`, if it is there: the return
   carry moves a value's entry into the caller's region, and a store's release
   only reclaims what this frame owns. */
static bool pool_remove(VM *vm, size_t base, Obj *o) {
    for (size_t i = base; i < vm->pool.count; i++) {
        if (vm->pool.entries[i].obj == o) {
            vm->pool.entries[i] = vm->pool.entries[--vm->pool.count];
            o->flags &= ~OBJ_F_POOLED;
            return true;
        }
    }
    return false;
}

/* Does the result pointer equal a tagged argument? The block is laid out with
   C alignment, so a pointer argument sits at an 8-aligned offset; the first
   argument's slot is overwritten by the result, so it was snapshotted before
   the call. A packed argument that happens to match only skips the pool. */
static bool arg_alias(const uint8_t *base, size_t block, const Obj *res) {
    for (size_t off = sizeof(void *); off + sizeof(void *) <= block;
         off += sizeof(void *)) {
        void *arg;
        memcpy(&arg, base + off, sizeof(void *));
        if (arg == (const void *)res) return true;
    }
    return false;
}

/* A `s.buffer` view is embedded in its String: promoting a view promotes the
   string, so the pool cannot free the bytes the view aliases. */
static Obj *promote_target(Obj *o) {
    if (o && o->kind == OBJ_ARRAY && (o->flags & OBJ_F_READONLY))
        return (Obj *)((uint8_t *)o - offsetof(String, view));
    return o;
}

/* ------------------------------------------------------------------ */
/* VM lifecycle                                                       */
/* ------------------------------------------------------------------ */

void vm_init(VM *vm, size_t global_size) {
    vm->global_size = global_size;
    vm->globals = (uint8_t *)calloc(1, global_size ? global_size : 1);
    vm->stack = NULL;
    vm->stack_cap = 0;
    vm->frame_count = 0;
    vm->pool.entries = NULL;
    vm->pool.count = 0;
    vm->pool.cap = 0;
    arena_init(&vm->arena);
    ob_set_arena(NULL);
}

void vm_free(VM *vm) {
    /* Still-pooled values are unreachable by construction: an aborted run
       strands nothing. */
    pool_collect(vm, 0, true);
    arena_free(&vm->arena);
    ob_set_arena(NULL);
    free(vm->pool.entries);
    free(vm->globals);
    free(vm->stack);
    vm->pool.entries = NULL;
    vm->pool.count = 0;
    vm->pool.cap = 0;
    vm->globals = NULL;
    vm->stack = NULL;
    vm->stack_cap = 0;
    vm->frame_count = 0;
}

/* ------------------------------------------------------------------ */
/* Execution                                                          */
/* ------------------------------------------------------------------ */

int vm_run(VM *vm, Function *program) {
    if (!stack_ensure(vm, program->frame_size + sizeof(void *))) return 1;

    Frame *f = &vm->frames[0];
    f->fn = program;
    f->closure = NULL;
    f->ip = 0;
    f->base = 0;
    f->ret_base = 0;
    f->pool_base = 0;
    f->arena_mark = arena_mark(&vm->arena);
    f->ret_own = OWN_DURABLE;
    vm->frame_count = 1;

/* Registers are byte offsets from the frame base. A tagged register holds a
   pointer to its `Obj` (null is NULL); a packed one holds its bytes. */
#define R(i) (*(void **)(vm->stack + f->base + (i)))

    for (;;) {
        Instruction ins = f->fn->code[f->ip++];

        switch (OP_GET(ins)) {
            case OP_HALT:
                return 0;

            case OP_LOADK: {
                size_t a = (size_t)OP_A(ins);
                int kind = (int)OP_N(ins);
                load_const(kind, vm->stack + f->base + a, &f->fn->consts[OP_BX(ins)]);
                break;
            }

            case OP_LOADNIL:
                R(OP_A(ins)) = NULL;
                break;

            case OP_ZERO:
                memset(vm->stack + f->base + OP_A(ins), 0, (size_t)OP_B(ins));
                break;

            case OP_MOVE:
                R(OP_A(ins)) = R(OP_B(ins));
                break;

            case OP_MOVEN: {
                size_t a = (size_t)OP_A(ins);
                size_t b = (size_t)OP_B(ins);
                size_t n = (size_t)OP_N(ins);
                /* `memmove`: a value whose static type is unknown is copied at
                   the tagged width, which can overlap the destination. */
                if (n) memmove(vm->stack + f->base + a, vm->stack + f->base + b, n);
                break;
            }

            case OP_GETGLOBAL: {
                size_t a = (size_t)OP_A(ins);
                size_t bx = (size_t)OP_BX(ins);
                size_t n = (size_t)OP_N(ins);
                if (n) memcpy(vm->stack + f->base + a, vm->globals + bx, n);
                break;
            }

            case OP_SETGLOBAL: {
                size_t a = (size_t)OP_A(ins);
                size_t bx = (size_t)OP_BX(ins);
                size_t n = (size_t)OP_N(ins);
                if (n) memcpy(vm->globals + bx, vm->stack + f->base + a, n);
                break;
            }

            case OP_ADD_INT:
            case OP_SUB_INT:
            case OP_MUL_INT:
            case OP_DIV_INT:
            case OP_MOD_INT: {
                size_t a = (size_t)OP_A(ins);
                size_t b = (size_t)OP_B(ins);
                size_t c = (size_t)OP_C(ins);
                int kind = (int)OP_N(ins);
                OpCode op = OP_GET(ins);
                bool div = (op == OP_DIV_INT || op == OP_MOD_INT);
                uint8_t *pa = vm->stack + f->base + a;
                const uint8_t *pb = vm->stack + f->base + b;
                const uint8_t *pc = vm->stack + f->base + c;
                bool zero = false;
                switch (kind) {
                    case KIND_BYTE: {
                        uint8_t x = *(const uint8_t *)pb, y = *(const uint8_t *)pc;
                        if (div && y == 0) { zero = true; break; }
                        *(uint8_t *)pa = op == OP_ADD_INT ? (uint8_t)(x + y)
                                       : op == OP_SUB_INT ? (uint8_t)(x - y)
                                       : op == OP_MUL_INT ? (uint8_t)(x * y)
                                       : op == OP_DIV_INT ? (uint8_t)(x / y)
                                       : (uint8_t)(x % y);
                        break;
                    }
                    case KIND_INT64: {
                        int64_t x = *(const int64_t *)pb, y = *(const int64_t *)pc;
                        if (div && y == 0) { zero = true; break; }
                        *(int64_t *)pa = op == OP_ADD_INT ? x + y
                                       : op == OP_SUB_INT ? x - y
                                       : op == OP_MUL_INT ? x * y
                                       : op == OP_DIV_INT ? x / y
                                       : x % y;
                        break;
                    }
                    case KIND_UINT32: {
                        uint32_t x = *(const uint32_t *)pb, y = *(const uint32_t *)pc;
                        if (div && y == 0) { zero = true; break; }
                        *(uint32_t *)pa = op == OP_ADD_INT ? x + y
                                        : op == OP_SUB_INT ? x - y
                                        : op == OP_MUL_INT ? x * y
                                        : op == OP_DIV_INT ? x / y
                                        : x % y;
                        break;
                    }
                    case KIND_UINT64: {
                        uint64_t x = *(const uint64_t *)pb, y = *(const uint64_t *)pc;
                        if (div && y == 0) { zero = true; break; }
                        *(uint64_t *)pa = op == OP_ADD_INT ? x + y
                                        : op == OP_SUB_INT ? x - y
                                        : op == OP_MUL_INT ? x * y
                                        : op == OP_DIV_INT ? x / y
                                        : x % y;
                        break;
                    }
                    default: {
                        int32_t x = *(const int32_t *)pb, y = *(const int32_t *)pc;
                        if (div && y == 0) { zero = true; break; }
                        *(int32_t *)pa = op == OP_ADD_INT ? x + y
                                       : op == OP_SUB_INT ? x - y
                                       : op == OP_MUL_INT ? x * y
                                       : op == OP_DIV_INT ? x / y
                                       : x % y;
                        break;
                    }
                }
                if (zero) {
                    fprintf(stderr, "vm error: division by zero\n");
                    return 1;
                }
                break;
            }

            case OP_ADD_FLOAT:
            case OP_SUB_FLOAT:
            case OP_MUL_FLOAT:
            case OP_DIV_FLOAT: {
                size_t a = (size_t)OP_A(ins);
                size_t b = (size_t)OP_B(ins);
                size_t c = (size_t)OP_C(ins);
                int kind = (int)OP_N(ins);
                OpCode op = OP_GET(ins);
                uint8_t *pa = vm->stack + f->base + a;
                const uint8_t *pb = vm->stack + f->base + b;
                const uint8_t *pc = vm->stack + f->base + c;
                if (kind == KIND_FLOAT64) {
                    double x = *(const double *)pb, y = *(const double *)pc;
                    *(double *)pa = op == OP_ADD_FLOAT ? x + y
                                  : op == OP_SUB_FLOAT ? x - y
                                  : op == OP_MUL_FLOAT ? x * y
                                  : x / y;
                } else {
                    float x = *(const float *)pb, y = *(const float *)pc;
                    *(float *)pa = op == OP_ADD_FLOAT ? x + y
                                 : op == OP_SUB_FLOAT ? x - y
                                 : op == OP_MUL_FLOAT ? x * y
                                 : x / y;
                }
                break;
            }

            case OP_NEG_INT: {
                size_t a = (size_t)OP_A(ins);
                size_t b = (size_t)OP_B(ins);
                int kind = (int)OP_N(ins);
                uint8_t *pa = vm->stack + f->base + a;
                const uint8_t *pb = vm->stack + f->base + b;
                switch (kind) {
                    case KIND_BYTE:  *(uint8_t *)pa = (uint8_t)(-*(const uint8_t *)pb); break;
                    case KIND_INT64: *(int64_t *)pa = -*(const int64_t *)pb; break;
                    case KIND_UINT32: *(uint32_t *)pa = (uint32_t)(-*(const uint32_t *)pb); break;
                    case KIND_UINT64: *(uint64_t *)pa = (uint64_t)(-*(const uint64_t *)pb); break;
                    default:         *(int32_t *)pa = -*(const int32_t *)pb; break;
                }
                break;
            }

            case OP_NEG_FLOAT: {
                size_t a = (size_t)OP_A(ins);
                size_t b = (size_t)OP_B(ins);
                int kind = (int)OP_N(ins);
                uint8_t *pa = vm->stack + f->base + a;
                const uint8_t *pb = vm->stack + f->base + b;
                if (kind == KIND_FLOAT64) *(double *)pa = -*(const double *)pb;
                else *(float *)pa = -*(const float *)pb;
                break;
            }

            case OP_BAND:
            case OP_BOR:
            case OP_BXOR: {
                size_t a = (size_t)OP_A(ins);
                size_t b = (size_t)OP_B(ins);
                size_t c = (size_t)OP_C(ins);
                int kind = (int)OP_N(ins);
                OpCode op = OP_GET(ins);
                uint8_t *pa = vm->stack + f->base + a;
                const uint8_t *pb = vm->stack + f->base + b;
                const uint8_t *pc = vm->stack + f->base + c;
                switch (kind) {
                    case KIND_BYTE: {
                        uint8_t x = *(const uint8_t *)pb, y = *(const uint8_t *)pc;
                        *(uint8_t *)pa = op == OP_BAND ? (uint8_t)(x & y)
                                       : op == OP_BOR ? (uint8_t)(x | y)
                                       : (uint8_t)(x ^ y);
                        break;
                    }
                    case KIND_INT32:
                    case KIND_UINT32: {
                        uint32_t x = *(const uint32_t *)pb, y = *(const uint32_t *)pc;
                        *(uint32_t *)pa = op == OP_BAND ? (x & y)
                                        : op == OP_BOR ? (x | y)
                                        : (x ^ y);
                        break;
                    }
                    case KIND_INT64:
                    case KIND_UINT64: {
                        uint64_t x = *(const uint64_t *)pb, y = *(const uint64_t *)pc;
                        *(uint64_t *)pa = op == OP_BAND ? (x & y)
                                        : op == OP_BOR ? (x | y)
                                        : (x ^ y);
                        break;
                    }
                    default: break;
                }
                break;
            }

            case OP_SHL:
            case OP_SHRU:
            case OP_SAR: {
                size_t a = (size_t)OP_A(ins);
                size_t b = (size_t)OP_B(ins);
                size_t c = (size_t)OP_C(ins);
                int kind = (int)OP_N(ins);
                OpCode op = OP_GET(ins);
                int64_t count = *(const int64_t *)(vm->stack + f->base + c);
                uint8_t *pa = vm->stack + f->base + a;
                const uint8_t *pb = vm->stack + f->base + b;
                unsigned long long bits = 0;
                switch (kind) {
                    case KIND_BYTE:   bits = 8;  break;
                    case KIND_INT32:
                    case KIND_UINT32: bits = 32; break;
                    case KIND_INT64:
                    case KIND_UINT64: bits = 64; break;
                    default: break;
                }
                if (bits == 0 || count < 0 || (unsigned long long)count >= bits) {
                    fprintf(stderr, "vm error: shift count out of range\n");
                    return 1;
                }
                switch (kind) {
                    case KIND_BYTE: {
                        uint8_t x = *(const uint8_t *)pb;
                        *(uint8_t *)pa = op == OP_SHL ? (uint8_t)(x << count)
                                       : (uint8_t)(x >> count);
                        break;
                    }
                    case KIND_INT32: {
                        int32_t x = *(const int32_t *)pb;
                        *(int32_t *)pa = op == OP_SHL ? (int32_t)((uint32_t)x << count)
                                       : op == OP_SAR ? (x >> count)
                                       : (int32_t)((uint32_t)x >> count);
                        break;
                    }
                    case KIND_UINT32: {
                        uint32_t x = *(const uint32_t *)pb;
                        *(uint32_t *)pa = op == OP_SHL ? (x << count) : (x >> count);
                        break;
                    }
                    case KIND_INT64: {
                        int64_t x = *(const int64_t *)pb;
                        *(int64_t *)pa = op == OP_SHL ? (int64_t)((uint64_t)x << count)
                                       : op == OP_SAR ? (x >> count)
                                       : (int64_t)((uint64_t)x >> count);
                        break;
                    }
                    case KIND_UINT64: {
                        uint64_t x = *(const uint64_t *)pb;
                        *(uint64_t *)pa = op == OP_SHL ? (x << count) : (x >> count);
                        break;
                    }
                    default: break;
                }
                break;
            }

            case OP_BNOT: {
                size_t a = (size_t)OP_A(ins);
                size_t b = (size_t)OP_B(ins);
                int kind = (int)OP_N(ins);
                uint8_t *pa = vm->stack + f->base + a;
                const uint8_t *pb = vm->stack + f->base + b;
                switch (kind) {
                    case KIND_BYTE:   *(uint8_t *)pa = (uint8_t)~*(const uint8_t *)pb; break;
                    case KIND_INT32:
                    case KIND_UINT32: *(uint32_t *)pa = ~*(const uint32_t *)pb; break;
                    case KIND_INT64:
                    case KIND_UINT64: *(uint64_t *)pa = ~*(const uint64_t *)pb; break;
                    default: break;
                }
                break;
            }

            case OP_EQ:
            case OP_NE:
            case OP_LT:
            case OP_GT:
            case OP_LE:
            case OP_GE: {
                size_t a = (size_t)OP_A(ins);
                size_t b = (size_t)OP_B(ins);
                size_t c = (size_t)OP_C(ins);
                int kind = (int)OP_N(ins);
                OpCode op = OP_GET(ins);
                const uint8_t *pb = vm->stack + f->base + b;
                const uint8_t *pc = vm->stack + f->base + c;
                bool res;
                switch (kind) {
                    case KIND_BYTE:
                        res = cmp_int(op, *(const uint8_t *)pb, *(const uint8_t *)pc);
                        break;
                    case KIND_INT32:
                        res = cmp_int(op, *(const int32_t *)pb, *(const int32_t *)pc);
                        break;
                    case KIND_UINT32:
                        res = cmp_uint(op, *(const uint32_t *)pb, *(const uint32_t *)pc);
                        break;
                    case KIND_INT64:
                        res = cmp_int(op, *(const int64_t *)pb, *(const int64_t *)pc);
                        break;
                    case KIND_UINT64:
                        res = cmp_uint(op, *(const uint64_t *)pb, *(const uint64_t *)pc);
                        break;
                    case KIND_FLOAT32:
                        res = cmp_float(op, *(const float *)pb, *(const float *)pc);
                        break;
                    case KIND_FLOAT64:
                        res = cmp_float(op, *(const double *)pb, *(const double *)pc);
                        break;
                    default: {
                        void *x = *(void **)pb, *y = *(void **)pc;
                        if (op == OP_EQ) res = values_equal(x, y);
                        else if (op == OP_NE) res = !values_equal(x, y);
                        else if (x && y && ((const Obj *)x)->kind == OBJ_STRING &&
                                 ((const Obj *)y)->kind == OBJ_STRING) {
                            const String *xs = (const String *)x, *ys = (const String *)y;
                            size_t n = xs->length < ys->length ? xs->length : ys->length;
                            int cmp = memcmp(string_data(xs), string_data(ys), n);
                            if (cmp == 0) cmp = (xs->length > ys->length)
                                                    - (xs->length < ys->length);
                            res = op == OP_LT ? cmp < 0
                                : op == OP_GT ? cmp > 0
                                : op == OP_LE ? cmp <= 0 : cmp >= 0;
                        } else {
                            res = false;
                        }
                        break;
                    }
                }
                *(int32_t *)(vm->stack + f->base + a) = res ? 1 : 0;
                break;
            }

            case OP_EQPACKED:
            case OP_NEPACKED: {
                size_t a = (size_t)OP_A(ins);
                size_t b = (size_t)OP_B(ins);
                size_t c = (size_t)OP_C(ins);
                size_t n = (size_t)OP_N(ins);
                bool eq = memcmp(vm->stack + f->base + b,
                                 vm->stack + f->base + c, n) == 0;
                if (OP_GET(ins) == OP_NEPACKED) eq = !eq;
                *(int32_t *)(vm->stack + f->base + a) = eq ? 1 : 0;
                break;
            }

            case OP_NOT: {
                size_t a = (size_t)OP_A(ins);
                size_t b = (size_t)OP_B(ins);
                int kind = (int)OP_N(ins);
                bool t = raw_truthy(kind, vm->stack + f->base + b);
                *(int32_t *)(vm->stack + f->base + a) = t ? 0 : 1;
                break;
            }

            case OP_JMP:
                f->ip = (uint32_t)((int32_t)f->ip + OP_SBX(ins));
                break;

            case OP_TEST: {
                size_t a = (size_t)OP_A(ins);
                int kind = (int)OP_N(ins);
                if (raw_truthy(kind, vm->stack + f->base + a)) f->ip++;
                break;
            }

            case OP_GETFIELD: {
                size_t a = (size_t)OP_A(ins);
                size_t b = (size_t)OP_B(ins);
                size_t c = (size_t)OP_C(ins);
                size_t n = (size_t)OP_N(ins);
                uint8_t *dst = vm->stack + f->base + a;
                Obj *obj = *(Obj **)(vm->stack + f->base + b);
                if (!obj) {
                    fprintf(stderr, "vm error: member access on null\n");
                    return 1;
                }
                if (obj->kind == OBJ_STRING) {
                    /* String's intrinsic fields, by index. `buffer` is the
                       embedded view, so handing it out allocates nothing. */
                    String *s = (String *)obj;
                    if (c == 0) {
                        /* The view aliases the string's bytes. It is handed
                           out freely: a store of it promotes the parent
                           (`OP_PROMOTE`), so the pool cannot free the bytes
                           while the view is live. */
                        *(Array **)dst = &s->view;
                    } else if (c == 1) {
                        int64_t len = (int64_t)s->length;
                        memcpy(dst, &len, n < sizeof(len) ? n : sizeof(len));
                    } else {
                        memset(dst, 0, n);
                    }
                } else if (obj->kind == OBJ_ARRAY) {
                    if (c == 0) {
                        int64_t len = (int64_t)((Array *)obj)->length;
                        memcpy(dst, &len, n < sizeof(len) ? n : sizeof(len));
                    } else {
                        memset(dst, 0, n);
                    }
                } else if (obj->kind == OBJ_OBJECT) {
                    Object *o = (Object *)obj;
                    if (c + n > o->base.size) {
                        fprintf(stderr,
                                "vm error: member access out of range (offset %zu, size %zu, object %zu)\n",
                                c, n, (size_t)o->base.size);
                        return 1;
                    }
                    memcpy(dst, object_data(o) + c, n);
                } else {
                    /* Silence here would leave R[A] holding stale bytes. */
                    fprintf(stderr, "vm error: member access on a non-object\n");
                    return 1;
                }
                break;
            }

            case OP_SETFIELD: {
                size_t a = (size_t)OP_A(ins);
                size_t b = (size_t)OP_B(ins);
                size_t c = (size_t)OP_C(ins);
                size_t n = (size_t)OP_N(ins);
                Obj *obj = *(Obj **)(vm->stack + f->base + a);
                if (obj && obj->kind == OBJ_OBJECT) {
                    Object *o = (Object *)obj;
                    if (b + n > o->base.size) {
                        fprintf(stderr,
                                "vm error: member store out of range (offset %zu, size %zu, object %zu)\n",
                                b, n, (size_t)o->base.size);
                        return 1;
                    }
                    memcpy(object_data(o) + b, vm->stack + f->base + c, n);
                } else {
                    /* Silence here would silently discard the write. */
                    fprintf(stderr, "vm error: cannot set a member on %s\n",
                            obj ? "a non-object" : "null");
                    return 1;
                }
                break;
            }

            case OP_CONV: {
                size_t a = (size_t)OP_A(ins);
                size_t b = (size_t)OP_B(ins);
                convert_value((int)OP_C(ins), (int)OP_N(ins),
                              vm->stack + f->base + a, vm->stack + f->base + b);
                break;
            }

            case OP_NEWOBJ: {
                int own = (int)OP_N(ins);
                if (own == OWN_ARENA) ob_set_arena(&vm->arena);
                Object *o = object_new((size_t)OP_BX(ins));
                if (own == OWN_ARENA) ob_set_arena(NULL);
                R(OP_A(ins)) = (void *)o;
                if ((own == OWN_POOLED || own == OWN_LOCAL) && poolable((Obj *)o))
                    pool_add(vm, (Obj *)o, own == OWN_LOCAL ? POOL_LOCAL : POOL_TEMP);
                break;
            }

            case OP_NEWARRAY: {
                size_t a = (size_t)OP_A(ins);
                size_t esize = (size_t)OP_B(ins);
                size_t cap = (size_t)OP_C(ins);
                int own = (int)OP_N(ins);
                if (own == OWN_ARENA) ob_set_arena(&vm->arena);
                Array *arr = array_new(esize);
                if (arr && cap && array_reserve(arr, cap) != 0) {
                    ob_set_arena(NULL);
                    fprintf(stderr, "vm error: out of memory\n");
                    return 1;
                }
                if (own == OWN_ARENA) ob_set_arena(NULL);
                if (!arr) {
                    fprintf(stderr, "vm error: out of memory\n");
                    return 1;
                }
                R(a) = arr;
                if ((own == OWN_POOLED || own == OWN_LOCAL) && poolable((Obj *)arr))
                    pool_add(vm, (Obj *)arr, own == OWN_LOCAL ? POOL_LOCAL : POOL_TEMP);
                break;
            }

            case OP_APPEND: {
                size_t a = (size_t)OP_A(ins);
                size_t b = (size_t)OP_B(ins);
                Array *arr = *(Array **)(vm->stack + f->base + a);
                if (!arr) {
                    fprintf(stderr, "vm error: append to a non-array\n");
                    return 1;
                }
                if (!(arr->base.flags & OBJ_F_OWNED)) {
                    fprintf(stderr, "vm error: cannot grow a non-heap array\n");
                    return 1;
                }
                if (arr->base.flags & OBJ_F_FIXED) {
                    fprintf(stderr, "vm error: cannot resize a fixed-size array\n");
                    return 1;
                }
                if (array_push(arr, vm->stack + f->base + b) != 0) {
                    fprintf(stderr, "vm error: array append failed\n");
                    return 1;
                }
                break;
            }

            case OP_GETINDEX: {
                size_t a = (size_t)OP_A(ins);
                Array *arr = *(Array **)(vm->stack + f->base + OP_B(ins));
                if (!arr) {
                    fprintf(stderr, "vm error: index into a non-array\n");
                    return 1;
                }
                int32_t i = *(const int32_t *)(vm->stack + f->base + OP_C(ins));
                if (i < 0 || (size_t)i >= arr->length) {
                    fprintf(stderr, "vm error: index %d out of bounds (length %zu)\n",
                            (int)i, arr->length);
                    return 1;
                }
                memcpy(vm->stack + f->base + a,
                       (const uint8_t *)arr->buffer + (size_t)i * arr->size_of_element,
                       arr->size_of_element);
                break;
            }

            case OP_SETINDEX: {
                Array *arr = *(Array **)(vm->stack + f->base + OP_A(ins));
                if (!arr) {
                    fprintf(stderr, "vm error: index into a non-array\n");
                    return 1;
                }
                if (arr->base.flags & OBJ_F_READONLY) {
                    fprintf(stderr,
                            "vm error: cannot write a string's bytes through its view\n");
                    return 1;
                }
                int32_t i = *(const int32_t *)(vm->stack + f->base + OP_B(ins));
                if (i < 0 || (size_t)i >= arr->length) {
                    fprintf(stderr, "vm error: index %d out of bounds (length %zu)\n",
                            (int)i, arr->length);
                    return 1;
                }
                memcpy((uint8_t *)arr->buffer + (size_t)i * arr->size_of_element,
                       vm->stack + f->base + OP_C(ins), arr->size_of_element);
                break;
            }

            case OP_ARRAY_POP: {
                size_t a = (size_t)OP_A(ins);
                size_t b = (size_t)OP_B(ins);
                Array *arr = *(Array **)(vm->stack + f->base + a);
                if (!arr) {
                    fprintf(stderr, "vm error: pop from a non-array\n");
                    return 1;
                }
                if (!(arr->base.flags & OBJ_F_OWNED)) {
                    fprintf(stderr, "vm error: cannot grow a non-heap array\n");
                    return 1;
                }
                if (arr->base.flags & OBJ_F_FIXED) {
                    fprintf(stderr, "vm error: cannot resize a fixed-size array\n");
                    return 1;
                }
                if (!array_pop(arr, vm->stack + f->base + b)) {
                    fprintf(stderr, "vm error: pop from an empty array\n");
                    return 1;
                }
                break;
            }

            case OP_ARRAY_INSERT: {
                size_t a = (size_t)OP_A(ins);
                size_t b = (size_t)OP_B(ins);
                size_t c = (size_t)OP_C(ins);
                Array *arr = *(Array **)(vm->stack + f->base + a);
                if (!arr) {
                    fprintf(stderr, "vm error: insert into a non-array\n");
                    return 1;
                }
                if (!(arr->base.flags & OBJ_F_OWNED)) {
                    fprintf(stderr, "vm error: cannot grow a non-heap array\n");
                    return 1;
                }
                if (arr->base.flags & OBJ_F_FIXED) {
                    fprintf(stderr, "vm error: cannot resize a fixed-size array\n");
                    return 1;
                }
                int32_t i = *(const int32_t *)(vm->stack + f->base + b);
                if (i < 0 || (size_t)i > arr->length) {
                    fprintf(stderr, "vm error: insert index %d out of bounds (length %zu)\n",
                            (int)i, arr->length);
                    return 1;
                }
                if (array_insert(arr, (size_t)i, vm->stack + f->base + c) != 0) {
                    fprintf(stderr, "vm error: array insert failed\n");
                    return 1;
                }
                break;
            }

            case OP_ARRAY_REMOVE: {
                size_t a = (size_t)OP_A(ins);
                size_t b = (size_t)OP_B(ins);
                size_t c = (size_t)OP_C(ins);
                Array *arr = *(Array **)(vm->stack + f->base + a);
                if (!arr) {
                    fprintf(stderr, "vm error: remove from a non-array\n");
                    return 1;
                }
                if (!(arr->base.flags & OBJ_F_OWNED)) {
                    fprintf(stderr, "vm error: cannot grow a non-heap array\n");
                    return 1;
                }
                if (arr->base.flags & OBJ_F_FIXED) {
                    fprintf(stderr, "vm error: cannot resize a fixed-size array\n");
                    return 1;
                }
                int32_t i = *(const int32_t *)(vm->stack + f->base + b);
                if (i < 0 || (size_t)i >= arr->length) {
                    fprintf(stderr, "vm error: remove index %d out of bounds (length %zu)\n",
                            (int)i, arr->length);
                    return 1;
                }
                array_remove(arr, (size_t)i, vm->stack + f->base + c);
                break;
            }

            case OP_ARRAY_FIXED: {
                Array *arr = *(Array **)(vm->stack + f->base + OP_A(ins));
                if (arr) arr->base.flags |= OBJ_F_FIXED;
                break;
            }

            case OP_ARRAY_REPEAT: {
                /* `[expr; n]` with a runtime count: append R[C] to arr(R[A]),
                   R[B] (int32) times. */
                size_t a = (size_t)OP_A(ins);
                size_t b = (size_t)OP_B(ins);
                size_t c = (size_t)OP_C(ins);
                int64_t count = *(const int32_t *)(vm->stack + f->base + b);
                if (count < 0) {
                    fprintf(stderr, "vm error: repeat count is negative\n");
                    return 1;
                }
                Array *arr = *(Array **)(vm->stack + f->base + a);
                if (!arr) {
                    fprintf(stderr, "vm error: append to a non-array\n");
                    return 1;
                }
                if (!(arr->base.flags & OBJ_F_OWNED)) {
                    fprintf(stderr, "vm error: cannot grow a non-heap array\n");
                    return 1;
                }
                if (arr->base.flags & OBJ_F_FIXED) {
                    fprintf(stderr, "vm error: cannot resize a fixed-size array\n");
                    return 1;
                }
                if (count > 0 && array_reserve(arr, (size_t)count) != 0) {
                    fprintf(stderr, "vm error: out of memory\n");
                    return 1;
                }
                for (int64_t i = 0; i < count; i++) {
                    if (array_push(arr, vm->stack + f->base + c) != 0) {
                        fprintf(stderr, "vm error: array append failed\n");
                        return 1;
                    }
                }
                break;
            }

            case OP_CALL: {
                size_t a = (size_t)OP_A(ins);
                Obj *callee = *(Obj **)(vm->stack + f->base + a);
                Function *fn;
                Closure *cl = NULL;
                if (callee && callee->kind == OBJ_CLOSURE) {
                    cl = (Closure *)callee;
                    fn = cl->fn;
                } else if (callee && callee->kind == OBJ_FUNC) {
                    fn = (Function *)callee;
                } else {
                    fprintf(stderr, "vm error: attempt to call a non-function\n");
                    return 1;
                }
                if (vm->frame_count >= VM_FRAMES_MAX) {
                    fprintf(stderr, "vm error: call stack overflow\n");
                    return 1;
                }
                size_t base = f->base + a + sizeof(void *);
                if (!stack_ensure(vm, base + fn->frame_size + sizeof(void *))) return 1;
                Frame *nf = &vm->frames[vm->frame_count++];
                nf->fn = fn;
                nf->closure = cl;
                nf->ip = 0;
                nf->base = base;
                nf->ret_base = f->base + a;
                nf->pool_base = vm->pool.count;
                nf->arena_mark = arena_mark(&vm->arena);
                nf->ret_own = (int)OP_N(ins);
                f = nf;
                break;
            }

            case OP_CLOSURE: {
                size_t a = (size_t)OP_A(ins);
                size_t b = (size_t)OP_B(ins);
                size_t c = (size_t)OP_C(ins);
                if (b >= f->fn->const_count || f->fn->consts[b].kind != CONST_FUNC) {
                    fprintf(stderr, "vm error: bad closure constant\n");
                    return 1;
                }
                Function *cfn = f->fn->consts[b].as.fn;
                Closure *cl = closure_new(cfn, cfn->up_total);
                if (cfn->up_total && !cl) {
                    fprintf(stderr, "vm error: out of memory\n");
                    return 1;
                }
                /* The captured values sit in R[C..] in the function's own
                   upvalue layout, so the copy is offset-for-offset. */
                for (size_t i = 0; i < cfn->up_count; i++)
                    memcpy(closure_up(cl) + cfn->up_off[i],
                           vm->stack + f->base + c + cfn->up_off[i],
                           cfn->up_size[i]);
                R(a) = cl;
                if (OP_N(ins) == OWN_POOLED && poolable((Obj *)cl))
                    pool_add(vm, (Obj *)cl, POOL_TEMP);
                break;
            }

            case OP_GETUPVAL: {
                size_t a = (size_t)OP_A(ins);
                size_t b = (size_t)OP_B(ins);
                size_t c = (size_t)OP_C(ins);
                if (!f->closure || b >= f->fn->up_count) {
                    fprintf(stderr, "vm error: no such upvalue\n");
                    return 1;
                }
                memcpy(vm->stack + f->base + a,
                       closure_up(f->closure) + f->fn->up_off[b], c);
                break;
            }

            case OP_CALLNATIVE: {
                size_t a = (size_t)OP_A(ins);
                int bx = (int)OP_B(ins);
                size_t block = (size_t)OP_C(ins);   /* argument block size */
                int own = (int)OP_N(ins);
                uint8_t *base = vm->stack + f->base + a;
                /* The result overwrites the first argument's slot, so the
                   alias guard needs its value from before the call. */
                void *first = NULL;
                if (own == OWN_POOLED || own == OWN_LOCAL)
                    memcpy(&first, base, sizeof(void *));
                /* An arena call site: whatever the native allocates for its
                   result dies with the frame's region. */
                if (own == OWN_ARENA) ob_set_arena(&vm->arena);
                OBY_ALLOC_NATIVE();
                native_call(bx, base, base);
                if (own == OWN_ARENA) ob_set_arena(NULL);
                if (own == OWN_POOLED || own == OWN_LOCAL) {
                    Obj *res = *(Obj **)base;
                    if (poolable(res) && res != first && !arg_alias(base, block, res))
                        pool_add(vm, res, own == OWN_LOCAL ? POOL_LOCAL : POOL_TEMP);
                }
                break;
            }

            case OP_PROMOTE: {
                Obj *o = R(OP_A(ins));
                if (o) {
                    /* A durable store of an arena value would dangle at the
                       next reset: codegen must have classified it as heap. */
                    assert(!(o->flags & OBJ_F_ARENA));
                    promote_target(o)->flags |= OBJ_F_PROMOTED;
                }
                break;
            }

            case OP_RELEASE: {
                /* A store is about to overwrite R[A]. The old value may still
                   be read while the new one is computed (`out = "${out}..."`),
                   so it is not freed here: demoting it to a temporary lets the
                   next collect reclaim it, once the statement is done. A value
                   owned by an outer frame is that frame's to reclaim. */
                Obj *o = R(OP_A(ins));
                if (o && (o->flags & OBJ_F_POOLED)) {
                    for (size_t i = f->pool_base; i < vm->pool.count; i++) {
                        if (vm->pool.entries[i].obj == o) {
                            vm->pool.entries[i].kind = POOL_TEMP;
                            break;
                        }
                    }
                }
                break;
            }

            case OP_COLLECT:
                pool_collect(vm, f->pool_base, false);
                arena_reset(&vm->arena, f->arena_mark);
                break;

            case OP_RETURN: {
                size_t a = (size_t)OP_A(ins);
                size_t b = (size_t)OP_B(ins);   /* bytes */
                size_t ret_base = f->ret_base;
                uint8_t *results = vm->stack + f->base + a;
                Obj *carry = NULL;
                PoolKind carry_kind = POOL_TEMP;
                bool keep_arena = false;
                if (OP_N(ins) && b >= sizeof(void *)) {
                    Obj *res = *(Obj **)results;
                    if (res && (res->flags & OBJ_F_ARENA)) {
                        /* A String built in the callee's arena. The caller's
                           slot decides: arena keeps it (its reset reclaims
                           it), anything else gets a heap copy. */
                        assert(res->kind == OBJ_STRING);
                        if (f->ret_own == OWN_ARENA) {
                            keep_arena = true;
                        } else {
                            String *s = (String *)res;
                            String *copy = string_new_len(string_data(s), s->length);
                            *(String **)results = copy;
                            /* The copy is added after this frame's collect,
                               like a carried entry. */
                            if (copy && f->ret_own != OWN_DURABLE) {
                                carry = (Obj *)copy;
                                carry_kind = f->ret_own == OWN_LOCAL ? POOL_LOCAL : POOL_TEMP;
                            }
                        }
                    } else if (res && (res->flags & OBJ_F_POOLED) &&
                               !(res->flags & OBJ_F_PROMOTED)) {
                        if (f->ret_own != OWN_DURABLE &&
                            pool_remove(vm, f->pool_base, res)) {
                            /* The caller's slot is frame-owned too: move the
                               entry into the caller's region, so its collect
                               (or its own store) reclaims the value. */
                            carry = res;
                            carry_kind = f->ret_own == OWN_LOCAL ? POOL_LOCAL : POOL_TEMP;
                        } else {
                            /* The caller owns it, or an outer frame does. */
                            res->flags |= OBJ_F_PROMOTED;
                        }
                    } else if (res && (res->flags & OBJ_F_READONLY)) {
                        /* A returned view: its parent must outlive it. */
                        promote_target(res)->flags |= OBJ_F_PROMOTED;
                    }
                }
                vm->frame_count--;
                if (vm->frame_count == 0) {
                    pool_collect(vm, f->pool_base, true);
                    arena_reset(&vm->arena, f->arena_mark);
                    return 0;
                }
                if (b) memmove(vm->stack + ret_base, results, b);
                pool_collect(vm, f->pool_base, true);
                /* A kept arena value sits above both marks, so this return
                   skips the reset: the caller's next collect reclaims it (and
                   the callee's other arena garbage with it). */
                if (!keep_arena) arena_reset(&vm->arena, f->arena_mark);
                if (carry) pool_add(vm, carry, carry_kind);
                f = &vm->frames[vm->frame_count - 1];
                break;
            }

            default:
                fprintf(stderr, "vm error: bad opcode %d\n", (int)OP_GET(ins));
                return 1;
        }
    }

#undef R
}

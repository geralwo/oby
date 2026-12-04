#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <string.h>
#include "compiler/sema.h"
#include "compiler/static_ownership.h"
#include "compiler/concurrency.h"
#include "compiler/parser.h"
#include "compiler/ast_emit.h"
#include "compiler/diag.h"
#include "core/embed.h"
#include "util.h"

/* Directory holding the prelude: `.oby` files always injected before the
   user script. Overridable at build time. */
#ifndef OBY_PRELUDE_DIR
#define OBY_PRELUDE_DIR "src/prelude"
#endif

static int declaration_find(Sema *s, const char *name) { return native_catalog_find(&s->natives, name); }
static const char *declaration_signature(Sema *s, int id) {
    const NativeDecl *d = native_catalog_at(&s->natives, id); return d ? d->signature : NULL;
}
static const char *declaration_name(Sema *s, int id) {
    const NativeDecl *d = native_catalog_at(&s->natives, id); return d ? d->name : "?";
}
static bool declaration_borrows(Sema *s, int id) {
    const NativeDecl *d = native_catalog_at(&s->natives, id); return d && d->borrows_arguments;
}
static bool declaration_owns(Sema *s, int id) {
    const NativeDecl *d = native_catalog_at(&s->natives, id); return d && d->returns_owned;
}

static Type *check_expr(Sema *s, ASTNode *node, Scope *scope);
static Type *lookup_builtin(Sema *s, const char *name);

/* Used by the numeric rules, which sit above these definitions. */
static bool is_numeric(Type *t);
static bool is_float_type(Type *t);

/* If `node` is a constant integer expression (a literal, optionally negated),
   return its value. Used for enum auto-increment and constant counts. */
static bool int_const_value(ASTNode *node, long long *out) {
    if (!node) return false;
    if (node->kind == AST_BOOL_LITERAL) {
        *out = !strcmp(node->as.literal.value, "true");
        return true;
    }
    if (node->kind == AST_NUMBER_LITERAL && node->token.kind == TOKEN_NUMBER) {
        unsigned long long v;
        if (!parse_int_literal(node->as.literal.value, &v)) return false;
        *out = (long long)v;
        return true;
    }
    if (node->kind == AST_UNARY_EXPR && node->as.unary.op.kind == TOKEN_MINUS) {
        long long v;
        if (int_const_value(node->as.unary.operand, &v)) { *out = -v; return true; }
    }
    /* A resolved enum constant. */
    if (node->kind == AST_PATH && node->sym && node->sym->has_const) {
        *out = (long)node->sym->const_value;
        return true;
    }
    return false;
}

/* ------------------------------------------------------------------ */
/* Diagnostics                                                        */
/* ------------------------------------------------------------------ */

/* How deep generic instantiation may nest before it is taken for runaway
   recursion (`Foo<T>` whose body names `Foo<T[]>` again, and so on). */
#define SEMA_MAX_INST_DEPTH 64

/* Instantiation (`plans/done/generics.md` Phase 3). Defined below, once the type
   body collectors are available. */
static Type *resolve_type_args(Sema *s, Symbol *sym, Array *args, Scope *scope, Token at);
static Type *segment_type(Sema *s, Symbol *sym, PathSegment *seg, Scope *scope, Token at);
static bool assignable(Sema *s, Type *target, Type *value);
static void collect_scope_symbols(Scope *scope, const char *name, Array *out);
static void collect_table_members(Sema *s, ASTNode *table, Type *owner, Scope *scope);
static void check_table(Sema *s, ASTNode *table, Type *owner, Scope *scope, bool definition);
static void check_member_assign(Sema *s, ASTNode *node, Scope *scope);
static bool creates_heap_value(Sema *s, ASTNode *value);
static bool borrows_parameter(ASTNode *value);
static ASTNode *named_heap_function(Symbol *sym);
static Type *check_slot_input(Sema *s, ASTNode *value, Scope *scope, Type *type,
                              Symbol *target, bool allow_global_source);
static Type *check_owned_field_input(Sema *s, ASTNode **value, Scope *scope, Type *type,
                                     bool require, bool *transferred);
static void record_borrow_escape(Sema *s, ASTNode *value, Scope *scope, bool store);
static void collect_type_members(Sema *s, Type *type);
static void check_type_body(Sema *s, Type *type);
static void synchronize_inherited_members(Sema *s, Type *type, unsigned depth);
static Array *resolve_type_arg_list(Sema *s, const char *what, Array *param_names,
                                    size_t want, bool has_pack, Array *written, Scope *scope, Token at);
static Symbol *instantiate_func(Sema *s, Symbol *tmpl, Array *args, Type *owner_inst, Token at);
static void expand_function_parameters(Sema *s, ASTNode *function, Scope *scope);
static void register_virtual_method(Sema *s, Symbol *tmpl, Symbol *result, Array *args, Token at);

static ASTNode *known_callback_literal(Symbol *sym) {
    if (!sym || sym->function_reassigned) return NULL;
    if (sym->callback_literal) return sym->callback_literal;
    if (sym->kind == SYM_MEMBER && !sym->is_method && !sym->is_static) return NULL;
    ASTNode *decl = sym->decl;
    if (decl && decl->kind == AST_ASSIGN && decl->as.assign.is_declaration)
        return decl->as.assign.value;
    if (decl && decl->kind == AST_MEMBER_ASSIGN && decl->as.member_assign.is_declaration)
        return decl->as.member_assign.value;
    /* An inferred member (`name := () -> T {...}`) declares through a bind. */
    if (decl && decl->kind == AST_BIND) {
        ASTNode *value = decl->as.bind.value;
        return value && value->kind == AST_FUNC_LITERAL ? value : NULL;
    }
    return decl && decl->kind == AST_FUNC_LITERAL ? decl : NULL;
}
static void check_consuming_arguments(Sema *s, ASTNode *call, Type *signature, Scope *scope);
static void check_free_argument(Sema *s, ASTNode *value);
static Symbol *checked_projection_base(ASTNode *value);
static void infer_receiver_result(Sema *s, ASTNode *func);

static bool is_private_release(Sema *s, int native_id) {
    return native_id >= 0 && native_id == declaration_find(s, "ob_free_unchecked");
}





/* An owned value passed as an argument: the read is tracked tentatively and
   the call-duration borrow is proven after all bodies are checked. */

/* A bind of a call result whose callee may turn out to lend its result from
   a parameter. Recorded during checking; resolved once the slot summaries
   exist (a lending callee's result borrows the argument, so the binding is a
   borrow, not an owner). */

static bool owned_call_result(const ASTNode *value) {
    (void)value; return false;
}

/* Generic functions (`plans/done/generics.md` Phase 7). */
static Symbol *resolve_generic_call(Sema *s, Symbol *tmpl, Array *written_args,
                                    Type **arg_types, size_t argc,
                                    Scope *scope, Token at, Type *owner_inst);

/* One instantiated body being checked: where the instantiation was asked for,
   so an error in the body can be reported there. */
typedef struct {
    Token tok;
    const char *file;
    const char *source;
    const char *name;   /* display name of the instance, for the note */
} InstFrame;

/* Report through the diag, but inside an instantiated body an error belongs to
   the use site: report it at the outermost frame's token and keep the body's
   own position as a context note — the generic's file is context, not the
   location. */
static void sema_report(Sema *s, int severity, Token tok, const char *msg) {
    size_t n = s->inst_frames ? array_length(s->inst_frames) : 0;
    InstFrame *outer = n ? (InstFrame *)array_get(s->inst_frames, 0) : NULL;
    if (outer && outer->file) {
        InstFrame *inner = (InstFrame *)array_back(s->inst_frames);
        const char *body_file = s->diag->file;
        int body_line = tok.line;
        const char *saved_file = s->diag->file;
        const char *saved_source = s->diag->source;
        diag_set_source(s->diag, outer->file, outer->source);
        if (severity == 1) diag_error(s->diag, outer->tok, "%s", msg);
        else diag_warning(s->diag, outer->tok, "%s", msg);
        diag_set_source(s->diag, saved_file, saved_source);
        diag_note(s->diag, body_file, body_line, "in '%s'",
                  inner && inner->name ? inner->name : "?");
        return;
    }
    if (severity == 1) diag_error(s->diag, tok, "%s", msg);
    else diag_warning(s->diag, tok, "%s", msg);
}

static void sema_error(Sema *s, Token tok, const char *fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    sema_report(s, 1, tok, buf);
    s->had_error = true;
}

static void sema_warning(Sema *s, Token tok, const char *fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    sema_report(s, 2, tok, buf);
}

/* ------------------------------------------------------------------ */
/* Small helpers                                                      */
/* ------------------------------------------------------------------ */

static const char *simple_path_name(ASTNode *node) {
    if (!node || node->kind != AST_PATH) return NULL;
    if (array_length(node->as.path.parts) != 1) return NULL;
    PathSegment *seg = (PathSegment *)array_get(node->as.path.parts, 0);
    return seg->name;
}

/* The member name of a compound assignment's operator (`+=` -> "+="). */
static const char *compound_op_name(TokenKind k) {
    switch (k) {
        case TOKEN_PLUS_EQUAL:    return "+=";
        case TOKEN_MINUS_EQUAL:   return "-=";
        case TOKEN_STAR_EQUAL:    return "*=";
        case TOKEN_SLASH_EQUAL:   return "/=";
        case TOKEN_PERCENT_EQUAL: return "%=";
        case TOKEN_AMP_EQUAL:     return "&=";
        case TOKEN_PIPE_EQUAL:    return "|=";
        case TOKEN_CARET_EQUAL:   return "^=";
        case TOKEN_SHIFT_LEFT_EQUAL:  return "<<=";
        case TOKEN_SHIFT_RIGHT_EQUAL: return ">>=";
        default:                  return "?=";
    }
}

/* The binary operator a compound assignment resolves (`+=` -> `+`). */
static TokenKind compound_base_op(TokenKind k) {
    switch (k) {
        case TOKEN_PLUS_EQUAL:    return TOKEN_PLUS;
        case TOKEN_MINUS_EQUAL:   return TOKEN_MINUS;
        case TOKEN_STAR_EQUAL:    return TOKEN_STAR;
        case TOKEN_SLASH_EQUAL:   return TOKEN_SLASH;
        case TOKEN_PERCENT_EQUAL: return TOKEN_PERCENT;
        case TOKEN_AMP_EQUAL:     return TOKEN_AMP;
        case TOKEN_PIPE_EQUAL:    return TOKEN_PIPE;
        case TOKEN_CARET_EQUAL:   return TOKEN_CARET;
        case TOKEN_SHIFT_LEFT_EQUAL:  return TOKEN_SHIFT_LEFT;
        case TOKEN_SHIFT_RIGHT_EQUAL: return TOKEN_SHIFT_RIGHT;
        default:                  return TOKEN_PLUS;
    }
}

/* A path node naming the first `count` segments of `path`. */
static ASTNode *path_prefix(Sema *s, ASTNode *path, size_t count) {
    ASTNode *n = ast_node_new(s->arena, AST_PATH, path->token);
    n->as.path.parts = arena_array_new(s->arena, sizeof(PathSegment));
    n->sema.syms = arena_array_new(s->arena, sizeof(Symbol *));
    n->as.path.is_global = path->as.path.is_global;
    for (size_t i = 0; i < count; i++) {
        PathSegment *seg = (PathSegment *)array_get(path->as.path.parts, i);
        array_push(n->as.path.parts, seg);
        if (path->sema.syms && i < array_length(path->sema.syms)) {
            Symbol *sym = *(Symbol **)array_get(path->sema.syms, i);
            array_push(n->sema.syms, &sym);
        }
    }
    size_t n_syms = array_length(n->sema.syms);
    if (n_syms > 0) {
        Symbol *last = *(Symbol **)array_get(n->sema.syms, n_syms - 1);
        n->sym = last;
        n->type = last->type;
    }
    return n;
}

/* Signedness is a property of the type's name in OBY: `byte` and names
   starting with `u` are unsigned, everything else packed is signed. */
/* True if every value of `from` is representable in `to` — the conversion
   cannot change the value. Same signedness only widens; an unsigned source
   fits a strictly wider signed one (byte -> int, uint -> int64); a signed
   source never fits an unsigned one (its negatives do not). */
static bool int_nests(Type *to, Type *from) {
    if (from->is_bool) return true;
    if (to->is_bool) return false;
    bool to_u = type_is_unsigned(to), from_u = type_is_unsigned(from);
    if (to_u == from_u) return to->size >= from->size;
    if (!from_u) return false;               /* signed -> unsigned */
    return from->size < to->size;            /* unsigned -> signed */
}

/* An integer literal (optionally negated): `*neg` is the sign, `*mag` the
   magnitude. Returns false when `node` is not exactly that, or the value does
   not fit 64 bits. Unlike `int_const_value` this is unsigned, so it reaches the
   whole `uint64` range. */
static bool literal_int_value(ASTNode *node, bool *neg, unsigned long long *mag) {
    bool n = false;
    if (node && node->kind == AST_UNARY_EXPR && node->as.unary.op.kind == TOKEN_MINUS) {
        node = node->as.unary.operand;
        n = true;
    }
    if (!node || node->kind != AST_NUMBER_LITERAL || node->token.kind != TOKEN_NUMBER)
        return false;
    unsigned long long u;
    if (!parse_int_literal(node->as.literal.value, &u)) return false;
    *neg = n;
    *mag = u;
    return true;
}

/* The largest magnitude a scalar integer type holds. */
static unsigned long long int_type_max(Type *t) {
    if (type_is_unsigned(t))
        return t->size >= 8 ? 18446744073709551615ull
             : t->size >= 4 ? 4294967295ull : t->size == 2 ? 65535ull : 255ull;
    return t->size >= 8 ? 9223372036854775807ull
         : t->size >= 4 ? 2147483647ull : 127ull;
}

/* True if an integer literal of this sign and magnitude is representable in a
   scalar integer type. */
static bool literal_fits(Type *t, bool neg, unsigned long long mag) {
    if (!t || t->kind != TYPE_PACKED || t->is_float || t->count > 0) return false;
    unsigned long long max = int_type_max(t);
    if (type_is_unsigned(t)) return !neg && mag <= max;
    return neg ? mag <= max + 1 : mag <= max;
}

/* The type an integer literal takes in the position `expect`: `expect` itself
   when the value fits, `unknown` (with a diagnostic) when it does not, and
   NULL when this is not an integer literal or `expect` is not an integer
   type — the ordinary rules then apply. */
static Type *adapt_literal_to(Sema *s, ASTNode *node, Type *expect) {
    /* A float literal takes the expected float type: `double d = 1.5` is a
       real double (the constant is stored 64-bit, so no float round trip),
       and `float f = 1.5` keeps the 4-byte meaning (decision 10). */
    if (node && node->kind == AST_NUMBER_LITERAL && node->token.kind == TOKEN_FLOAT &&
        expect && is_float_type(expect)) {
        node->type = expect;
        return expect;
    }
    bool neg;
    unsigned long long mag;
    if (!literal_int_value(node, &neg, &mag)) return NULL;
    if (!expect || expect->is_bool || expect->kind == TYPE_ENUM || !is_numeric(expect) ||
        is_float_type(expect))
        return NULL;
    if (!literal_fits(expect, neg, mag)) {
        char tn[64];
        type_str(expect, tn, sizeof(tn));
        sema_error(s, node->token, "value %s%llu does not fit '%s'",
                   neg ? "-" : "", mag, tn);
        node->type = s->types.unknown;
        return s->types.unknown;
    }
    node->type = expect;
    return expect;
}

/* A literal operand takes the other operand's integer type when the two types
   are not already compatible (`u + 1`); otherwise the ordinary promotion
   handles the widening (`i + i64`). */
static void adapt_operand_literal(Sema *s, ASTNode *side, Type **type, Type *other) {
    Type *t = *type;
    if (!t || !other) return;
    if (t->is_bool || other->is_bool) return;
    if (t->kind == TYPE_UNKNOWN || other->kind == TYPE_UNKNOWN) return;
    if (!is_numeric(t) || !is_numeric(other)) return;
    if (is_float_type(t) || is_float_type(other)) return;
    if (int_nests(t, other) || int_nests(other, t)) return;
    Type *nt = adapt_literal_to(s, side, other);
    if (nt) *type = nt;
}

static bool is_float_type(Type *t) {
    if (!t) return false;
    if (t->kind == TYPE_ENUM && t->base) return is_float_type(t->base);
    return t->kind == TYPE_PACKED && t->is_float;
}

static bool is_numeric(Type *t) {
    if (!t) return false;
    if (t->kind == TYPE_ENUM) return is_numeric(t->base);
    /* A packed aggregate (a user packed type) is storage, not a number. */
    return t->kind == TYPE_PACKED && t->count == 0;
}

/* A user packed type: `count` elements of `base`, stored inline. */
static bool is_packed_agg(Type *t) {
    return t && t->kind == TYPE_PACKED && t->count > 0;
}

/* An inferred type that came from `null` alone is unusable — nothing is
   assignable to it — so such a declaration has to name a type. */
static bool null_inferred(Type *t) {
    if (!t) return false;
    if (t->kind == TYPE_NULL) return true;
    if (t->kind == TYPE_ARRAY) return t->base && t->base->kind == TYPE_NULL;
    return false;
}

/* ------------------------------------------------------------------ */
/* Path / file helpers                                                */
/* ------------------------------------------------------------------ */

static const char *path_dir(const char *path, Arena *arena) {
    const char *slash = strrchr(path, '/');
    const char *bslash = strrchr(path, '\\');
    if (bslash && (!slash || bslash > slash)) slash = bslash;
    if (!slash) return ".";
    size_t len = (size_t)(slash - path);
    char *dir = (char *)arena_alloc(arena, len + 1);
    memcpy(dir, path, len);
    dir[len] = '\0';
    return dir;
}

static char *path_join(Arena *arena, const char *dir, const char *rel) {
    size_t dl = strlen(dir), rl = strlen(rel);
    char *out = (char *)arena_alloc(arena, dl + rl + 2);
    memcpy(out, dir, dl);
    out[dl] = '/';
    memcpy(out + dl + 1, rel, rl);
    out[dl + 1 + rl] = '\0';
    return out;
}

typedef struct {
    size_t start;
    size_t len;
} path_seg_t;

/* Fold the spellings of one path onto one string (`\` -> `/`, drop `.` and
   empty segments, cancel `segment/..`) so the pragma-once check sees the same
   file through `./`, `..` and mixed separators. Purely lexical: a `..` that
   has nothing to cancel is kept, so `../a` stays `../a`. */
static char *path_normalize(Arena *arena, const char *path) {
    size_t len = strlen(path);
    bool absolute = len > 0 && (path[0] == '/' || path[0] == '\\');
    path_seg_t *segs = (path_seg_t *)arena_alloc(arena, (len + 1) * sizeof(path_seg_t));
    size_t n = 0;
    size_t i = 0;
    while (i < len) {
        while (i < len && (path[i] == '/' || path[i] == '\\')) i++;
        size_t start = i;
        while (i < len && path[i] != '/' && path[i] != '\\') i++;
        size_t slen = i - start;
        if (slen == 0) continue;                               /* "//" */
        if (slen == 1 && path[start] == '.') continue;         /* "." */
        if (slen == 2 && path[start] == '.' && path[start + 1] == '.') {
            path_seg_t *prev = n > 0 ? &segs[n - 1] : NULL;
            bool prev_is_dotdot = prev && prev->len == 2 &&
                                  path[prev->start] == '.' && path[prev->start + 1] == '.';
            if (prev && !prev_is_dotdot) {                     /* `a/..` cancels */
                n--;
                continue;
            }
        }
        segs[n].start = start;
        segs[n].len = slen;
        n++;
    }

    size_t out_len = absolute ? 1 : 0;
    for (size_t k = 0; k < n; k++) out_len += segs[k].len + (k > 0 ? 1 : 0);
    if (out_len == 0) {
        char *dot = (char *)arena_alloc(arena, 2);
        dot[0] = '.';
        dot[1] = '\0';
        return dot;
    }
    char *out = (char *)arena_alloc(arena, out_len + 1);
    size_t o = 0;
    if (absolute) out[o++] = '/';
    for (size_t k = 0; k < n; k++) {
        if (k > 0) out[o++] = '/';
        memcpy(out + o, path + segs[k].start, segs[k].len);
        o += segs[k].len;
    }
    out[o] = '\0';
    return out;
}

/* Sources are looked up in the frontend's source provider first (the language
   server's open buffers, so an import is seen as it is being edited), then in
   the embedded table (the prelude is baked into the binary, so it is found
   from any working directory), then on disk. The copy is malloc'd and
   NUL-terminated, like `read_file`'s. */
static char *source_read(Sema *s, const char *path) {
    const char *held = s->read_source ? s->read_source(s->read_ctx, path) : NULL;
    if (held) {
        size_t len = strlen(held);
        char *copy = (char *)malloc(len + 1);
        if (!copy) return NULL;
        memcpy(copy, held, len + 1);
        return copy;
    }
    const EmbeddedFile *file = embed_lookup(path);
    if (!file) return read_file(path);
    char *copy = (char *)malloc(file->len + 1);
    if (!copy) return NULL;
    memcpy(copy, file->data, file->len);
    copy[file->len] = '\0';
    return copy;
}

static bool source_exists(Sema *s, const char *path) {
    if (s->read_source && s->read_source(s->read_ctx, path)) return true;
    if (embed_lookup(path)) return true;
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    fclose(f);
    return true;
}

/* ------------------------------------------------------------------ */
/* Type resolution                                                    */
/* ------------------------------------------------------------------ */

static Type *resolve_path(Sema *s, ASTNode *node, Scope *scope);
static Symbol *lookup_type_name(Scope *scope, const char *name);

static bool moved_reference(const Symbol *sym) {
    (void)sym; return false;
}

static bool inferred_return_capture(Sema *s, const Symbol *sym) {
    size_t depth = array_length(s->func_stack);
    if (!sym->is_owned || depth < 2) return false;
    ASTNode *closure = *(ASTNode **)array_get(s->func_stack, depth - 1);
    ASTNode *parent = *(ASTNode **)array_get(s->func_stack, depth - 2);
    return closure->sema.infer_return_captures && parent->sema.func_id == sym->def_func;
}

/* Unsupported lifetimes keep legacy allocation and promotion. An explicit
   move, however, promises that the compiler can account for every alias. */
static void ownership_escape_site(Sema *s, Symbol *sym, Token at);

static void ownership_escape_site(Sema *s, Symbol *sym, Token at) {
    (void)s; (void)sym; (void)at;
}

/* The name a receiver is written with. An instance is written as its
   template's name — `(Box b)` inside `Box<T>` — not its display name
   (`Box<int>`), which is not an identifier. */
static const char *owner_decl_name(Type *owner) {
    if (!owner) return NULL;
    return owner->origin ? owner->origin->name : owner->name;
}

/* True when `owner` is a *declared* type — a `type { ... }` body — rather than
a `{}` literal's structural type. Only a declared type's function members are
methods: a structural type is named after the variable it was bound to
(`o = { cb = ... }`), which is not a type name, so its function members stay
plain values (issue 01). */
static bool owner_is_declared(Sema *s, Type *owner) {
    if (!owner) return false;
    /* An instance is named exactly when its template is. */
    Type *decl = owner->origin ? owner->origin : owner;
    /* A member type's symbol is in its owner's members scope, not in global
       (`plans/qualified_type_declarations.md`); `decl_sym` is where the
       declaration put it. */
    if (decl->decl_sym && decl->decl_sym->kind == SYM_TYPE &&
        decl->decl_sym->type == decl)
        return true;
    if (!decl->name) return false;
    Symbol *t = lookup_type_name(s->global, decl->name);
    return t && t->kind == SYM_TYPE && t->type == decl;
}

/* The enclosing declared type's own simple name, for a bare name that has no
   symbol of its own: inside `Box`'s body, `Box` means the type — even when the
   type is a member (`Terminal::Box`), whose name is not in the global scope
   (`plans/qualified_type_declarations.md`). NULL when the name is not the
   owner's, or the owner is a `{}` literal's structural type. */
static Symbol *owner_name_symbol(Sema *s, const char *name) {
    Type *owner = s->cur_owner;
    if (!owner || !name) return NULL;
    Type *decl = owner->origin ? owner->origin : owner;
    if (!decl->name || strcmp(decl->name, name) != 0) return NULL;
    return decl->decl_sym;
}

/* Define a value binding. A local or parameter remembers the function that
   declared it, so a reference from a nested function can be recognised as a
   capture (see `note_capture`). */
/* Record a declaration's name token on its symbol, for tooling (the language
   server's go-to-definition). */
static Symbol *sym_tok(Symbol *sym, Token tok) {
    if (sym) sym->decl_tok = tok;
    return sym;
}

static Symbol *define_value(Sema *s, Scope *scope, const char *name, Type *type,
                            Token tok) {
    Symbol *sym = scope_define(s->arena, scope, name, type, SYM_VALUE, false);
    if (sym) {
        sym->def_func = (scope == s->global) ? -1 : s->cur_func;
        sym->decl_tok = tok;
    }
    return sym;
}

/* True if `sym` is a local of an enclosing function seen from the function being
   checked — i.e. a captured variable. */
static bool is_captured(Sema *s, Symbol *sym) {
    return sym && sym->kind == SYM_VALUE && !sym->is_global && !sym->has_const &&
           sym->def_func >= 0 && sym->def_func != s->cur_func;
}

/* Record that `sym` — a local of an enclosing function — is captured. Every
   function literal between the declaration and here must carry it, so that the
   innermost creation site can copy its value. */
static void note_capture(Sema *s, Symbol *sym) {
    if (!is_captured(s, sym)) return;
    for (size_t i = array_length(s->func_stack); i > 0; i--) {
        ASTNode *lit = *(ASTNode **)array_get(s->func_stack, i - 1);
        if (lit->sema.func_id <= sym->def_func) break;   /* not nested inside it */
        if (!lit->sema.upvalues) lit->sema.upvalues = arena_array_new(s->arena, sizeof(Symbol *));
        bool seen = false;
        for (size_t j = 0; j < array_length(lit->sema.upvalues); j++) {
            if (*(Symbol **)array_get(lit->sema.upvalues, j) == sym) { seen = true; break; }
        }
        if (!seen) array_push(lit->sema.upvalues, &sym);
    }
}



static void check_access(Sema *s, Symbol *sym, Token at) {
    if (!symbol_accessible(sym, s->access_owner))
        sema_error(s, at, "member '%s' is private to type '%s'", sym->name,
                   sym->declaring_type && sym->declaring_type->name ? sym->declaring_type->name : "?");
}

static void member_visibility(Sema *s, Symbol *sym, ASTNode *decl, Type *owner) {
    if (!sym) return;
    if (decl->is_private && !owner_is_declared(s, owner))
        sema_error(s, decl->token, "private members require a named type or struct");
    sym->is_private = decl->is_private;
    sym->declaring_type = owner;
}

/* A pack has no runtime type. Only list positions may expand it. */
static Type *resolve_pack(Sema *s, ASTNode *node, Scope *scope) {
    while (node && node->kind == AST_PACK_EXPANSION) node = node->as.unary.operand;
    if (node && node->kind == AST_PATH && array_length(node->as.path.parts) == 1) {
        PathSegment *part = array_get(node->as.path.parts, 0);
        Symbol *sym = lookup_type_name(scope, part->name);
        if (!part->type_args && sym && sym->type && sym->type->is_type_pack) return sym->type;
    }
    sema_error(s, node ? node->token : (Token){0}, "a type expansion requires a declared type parameter pack");
    return NULL;
}

static void bind_type_parameters(Sema *s, Scope *scope, Array *names, Array *args, bool has_pack) {
    for (size_t i = 0; i < array_length(names); i++) {
        Type *type = args && i < array_length(args) ? *(Type **)array_get(args, i) : s->types.unknown;
        if (!args && has_pack && i + 1 == array_length(names)) type = type_pack(&s->types, NULL, 0);
        scope_define(s->arena, scope, *(char **)array_get(names, i), type, SYM_TYPE, false)->type_parameter = true;
    }
}

static bool incomplete_value(const Type *type) {
    return type && !type->referent && type->kind == TYPE_INCOMPLETE;
}
static void require_value_layout(Sema *s, Type *type, Token at) {
    if (incomplete_value(type)) sema_error(s, at, "incomplete type '%s' has no value layout; use ref<%s>", type->name, type->name);
}
static bool source_c_type(Sema *s, Type *type, bool result, unsigned depth);
static bool source_c_signature(Sema *s, Type *signature, unsigned depth) {
    if (!signature || signature->referent || signature->kind != TYPE_FUNC || signature->c_variadic || depth > 48 ||
        signature->param_count > 64 || !source_c_type(s, signature->ret, true, depth + 1)) return false;
    for (size_t i = 0; i < signature->param_count; i++)
        if (type_param_moves(signature, i) || !source_c_type(s, signature->params[i], false, depth + 1)) return false;
    return true;
}

static Type *resolve_type_node(Sema *s, ASTNode *node, Scope *scope) {
    if (!node) return s->types.void_type;
    if (node->kind == AST_PATH && array_length(node->as.path.parts) == 1) {
        PathSegment *part = array_get(node->as.path.parts, 0);
        if (strcmp(part->name, "cfunc") == 0 && part->type_args) {
            if (array_length(part->type_args) != 1) {
                sema_error(s, node->token, "cfunc<T> requires one function type argument");
                return node->type = s->types.unknown;
            }
            Type *signature = resolve_type_node(s, *(ASTNode **)array_get(part->type_args, 0), scope);
            if (signature->kind != TYPE_UNKNOWN && !source_c_signature(s, signature, 0)) {
                sema_error(s, node->token, "cfunc<T> requires a concrete function signature using C-compatible types");
                return node->type = s->types.unknown;
            }
            return node->type = signature->kind == TYPE_UNKNOWN ? signature : type_cfunc(&s->types, signature);
        }
        if (strcmp(part->name, "ref") == 0 && part->type_args) {
            if (array_length(part->type_args) != 1) {
                sema_error(s, node->token, "ref<T> requires one type argument");
                return node->type = s->types.unknown;
            }
            ASTNode *argument = *(ASTNode **)array_get(part->type_args, 0);
            Type *base = resolve_type_node(s, argument, scope);
            return node->type = type_reference(&s->types, base);
        }
    }
    if (node->kind == AST_PATH) {
        Type *type = resolve_path(s, node, scope);
        if (type && type->is_type_pack) {
            sema_error(s, node->token, "a type parameter pack must be expanded with '...'");
            return node->type = s->types.unknown;
        }
        if (type && type->is_namespace) {
            sema_error(s, node->token, "namespace '%s' is not a value type", type->name);
            return node->type = s->types.unknown;
        }
        return type;
    }
    if (node->kind == AST_ARRAY_TYPE) {
        Type *elem = resolve_type_node(s, node->as.array_type.element, scope);
        require_value_layout(s, elem, node->token);
        size_t len = node->as.array_type.has_length ? node->as.array_type.length : 0;
        node->type = type_array(&s->types, elem, len);
        return node->type;
    }
    if (node->kind == AST_FUNC_TYPE) {
        Array *params = arena_array_new(s->arena, sizeof(Type *));
        Array *moves = arena_array_new(s->arena, sizeof(bool));
        for (size_t i = 0; i < array_length(node->as.func_type.params); i++) {
            ASTNode *param = *(ASTNode **)array_get(node->as.func_type.params, i);
            bool move = node->as.func_type.param_moves && *(bool *)array_get(node->as.func_type.param_moves, i);
            if (param->kind == AST_PACK_EXPANSION) {
                Type *pack = resolve_pack(s, param, scope);
                if (!pack) continue;
                for (size_t j = 0; j < pack->param_count; j++) {
                    array_push(params, &pack->params[j]);
                    array_push(moves, &move);
                }
            } else {
                Type *type = resolve_type_node(s, param, scope);
                require_value_layout(s, type, param->token);
                array_push(params, &type);
                array_push(moves, &move);
            }
        }
        Type *ret = resolve_type_node(s, node->as.func_type.ret, scope);
        require_value_layout(s, ret, node->token);
        return node->type = type_func_modes(&s->types, params->buffer, moves->buffer, array_length(params), ret);
    }
    if (node->kind == AST_PACK_EXPANSION)
        sema_error(s, node->token, "a type pack can only expand inside a type list");
    return s->types.unknown;
}

/* The member's declaration position in `owner`'s member scope, or -1.
   `scope_define` appends, so the position is declaration order — the order the
   fields are initialised in. */
static int member_index(Type *owner, Symbol *member) {
    if (!owner || !owner->members || !member) return -1;
    Array *syms = owner->members->symbols;
    for (size_t i = 0; syms && i < array_length(syms); i++) {
        if (*(Symbol **)array_get(syms, i) == member) return (int)i;
    }
    return -1;
}

/* Only a lexically visible receiver supplies implicit member access. A
   separately checked global/generic function cannot borrow its caller's self. */
static Symbol *lexical_receiver(Sema *s, Scope *scope) {
    if (s->func_depth <= 0 || !s->cur_receiver) return NULL;
    return scope_lookup(scope, "self") == s->cur_receiver ? s->cur_receiver : NULL;
}

static Symbol *receiver_local(Sema *s, Scope *scope, const char *name) {
    if (!lexical_receiver(s, scope)) return NULL;
    for (Scope *sc = scope; sc; sc = sc->parent) {
        Symbol *sym = scope_lookup_local(sc, name);
        if (sym && !sym->is_global && sym->kind != SYM_MEMBER && sym->kind != SYM_TYPE)
            return sym;
    }
    return NULL;
}

static Symbol *lookup_value_name(Sema *s, Scope *scope, const char *name) {
    Symbol *local = receiver_local(s, scope, name);
    return local ? local : scope_lookup(scope, name);
}

/* Normalize expressions before ownership/call/lvalue analysis. Do not cross a
   function, table, or type scope: those are checked with their own bindings. */
static void qualify_receiver_expr(Sema *s, ASTNode *node, Scope *scope) {
    if (!node || !lexical_receiver(s, scope)) return;
    switch (node->kind) {
        case AST_PATH: {
            if (node->as.path.is_global || !array_length(node->as.path.parts)) return;
            PathSegment *first = array_get(node->as.path.parts, 0);
            if (receiver_local(s, scope, first->name)) return;
            Symbol *receiver = lexical_receiver(s, scope);
            Type *owner = receiver->type;
            Symbol *member = owner && owner->members ? scope_lookup_local(owner->members, first->name) : NULL;
            if (!member || member->is_static || member->kind == SYM_TYPE) return;
            Symbol *visible = scope_lookup(scope, first->name);
            /* Lexical bindings win; a table literal cannot hide the method's
               receiver behind a new field of the same name. */
            if (visible && visible != member && !visible->is_global && visible->kind != SYM_MEMBER) return;
            PathSegment self = { .name = "self" };
            first->is_static = false;
            array_insert(node->as.path.parts, 0, &self);
            return;
        }
        case AST_CALL:
            qualify_receiver_expr(s, node->as.call.callee, scope);
            for (size_t i = 0; i < array_length(node->as.call.args); i++)
                qualify_receiver_expr(s, *(ASTNode **)array_get(node->as.call.args, i), scope);
            return;
        case AST_INDEX:
            qualify_receiver_expr(s, node->as.index.target, scope);
            qualify_receiver_expr(s, node->as.index.index, scope);
            return;
        case AST_MEMBER_ACCESS:
            qualify_receiver_expr(s, node->as.member_access.object, scope);
            return;
        case AST_BINARY_EXPR:
            qualify_receiver_expr(s, node->as.binary.left, scope);
            qualify_receiver_expr(s, node->as.binary.right, scope);
            return;
        case AST_UNARY_EXPR:
            qualify_receiver_expr(s, node->as.unary.operand, scope);
            return;
        case AST_CONDITIONAL_EXPR:
            qualify_receiver_expr(s, node->as.conditional.cond, scope);
            qualify_receiver_expr(s, node->as.conditional.then_expr, scope);
            qualify_receiver_expr(s, node->as.conditional.else_expr, scope);
            return;
        case AST_ARRAY_LITERAL:
            qualify_receiver_expr(s, node->as.array.repeat, scope);
            qualify_receiver_expr(s, node->as.array.count_expr, scope);
            for (size_t i = 0; i < array_length(node->as.array.elements); i++)
                qualify_receiver_expr(s, *(ASTNode **)array_get(node->as.array.elements, i), scope);
            return;
        case AST_INTERPOLATED_STRING:
            for (size_t i = 0; i < array_length(node->as.interpolated.parts); i++)
                qualify_receiver_expr(s, *(ASTNode **)array_get(node->as.interpolated.parts, i), scope);
            return;
        default:
            return;
    }
}

static Type *resolve_path(Sema *s, ASTNode *node, Scope *scope) {
    Array *parts = node->as.path.parts;
    size_t n = array_length(parts);
    if (n == 0) return s->types.unknown;

    /* Record the resolved symbol for each segment so codegen can emit loads
       without re-resolving. */
    node->sema.syms = arena_array_new(s->arena, sizeof(Symbol *));

    PathSegment *first = (PathSegment *)array_get(parts, 0);
    /* The segment that carries any `<...>` arguments (a rewrite below may
       insert a receiver in front of it). */
    PathSegment *type_seg = first;
    /* `$name` is an explicit global: it resolves in the global scope only. */
    Symbol *sym = node->as.path.is_global ? scope_lookup_local(s->global, first->name)
                                          : lookup_value_name(s, scope, first->name);
    if (sym && node->as.path.is_global && sym->kind == SYM_TYPE) {
        sema_error(s, node->token, "'%s' is a type, and '$' names a global value",
                   first->name);
        node->type = s->types.unknown;
        return s->types.unknown;
    }
    if (sym && !node->as.path.is_global && s->func_depth > 0 &&
        sym->kind == SYM_MEMBER && !sym->is_static) {
        sema_error(s, node->token, "instance member '%s' requires an instance receiver", first->name);
        return node->type = s->types.unknown;
    }
    /* Inside a function a bare name never reaches a global *variable*: those are
       written `$name`. Global functions stay visible (a call is not state). */
    if (sym && !node->as.path.is_global && s->func_depth > 0 &&
        sym->is_global && sym->kind == SYM_VALUE) {
        sema_error(s, node->token,
                   "'%s' is a global; inside a function read it as '$%s'",
                   first->name, first->name);
        node->type = s->types.unknown;
        return s->types.unknown;
    }
    /* The enclosing declared type's own name — `Widget` inside
       `Terminal::Widget`, whose name is not in the global scope. */
    if (!sym && !node->as.path.is_global) sym = owner_name_symbol(s, first->name);
    if (!sym) {
        sema_error(s, node->token,
                   node->as.path.is_global ? "unknown global '%s'" : "unknown name '%s'",
                   first->name);
        node->type = s->types.unknown;
        return s->types.unknown;
    }
    if (sym->is_global && sym->kind == SYM_VALUE && s->func_depth > 0)
        sym->global_lifetime_dynamic = true;
    if (sym->value_pack) {
        sema_error(s, node->token, "value parameter pack '%s' must be expanded with '...'", sym->name);
        return node->type = s->types.unknown;
    }
    if (moved_reference(sym)) {
        if (sym->is_moved)
            sema_error(s, first->tok, "owned local '%s' was already moved", sym->name);
        else
            sema_error(s, first->tok, "alias '%s' is used after its owner '%s' was moved",
                       sym->name, sym->borrow_owner->name);
        return node->type = s->types.unknown;
    }
    /* A generic function is a template, not a value: it has no storage. */
    if (sym->is_generic) {
        sema_error(s, node->token,
                   "'%s' is a generic function; call it (its type arguments are "
                   "inferred from the arguments, or name them: '%s<int>(...)').",
                   first->name, first->name);
        node->type = s->types.unknown;
        return s->types.unknown;
    }
    array_push(node->sema.syms, &sym);
    /* A member's initializer is evaluated while the object is being built, so
       it can read a sibling only when that one already has its value: members
       are built in declaration order. Reading itself, or a later member, would
       read a field that was not initialised yet. */
    if (s->in_default > 0 && sym->kind == SYM_MEMBER && !sym->is_static) {
        int at = member_index(s->cur_owner, sym);
        int self = member_index(s->cur_owner, s->default_member);
        if (self < 0 || at < 0 || at >= self) {
            sema_error(s, node->token,
                       self >= 0 && at == self
                           ? "a member default cannot read itself ('%s')"
                           : "'%s' is declared after this member; a default can only "
                             "read members declared before it",
                       first->name);
            node->type = s->types.unknown;
            return s->types.unknown;
        }
    }
    note_capture(s, sym);

    /* Inside a `{}` literal's field values the owner's members are searched
       first, so a member that shares a name with a type or a local/parameter of
       the enclosing scope silently wins. Flag that. */
    if (s->field_enclosing && sym->kind == SYM_MEMBER) {
        Symbol *outer = scope_lookup(s->field_enclosing, first->name);
        if (outer && (outer->kind == SYM_TYPE ||
                      (outer->kind == SYM_VALUE && !outer->is_global)))
            sema_error(s, node->token, "member '%s' shadows %s of the same name",
                       first->name, outer->kind == SYM_TYPE ? "a type" : "a local");
    }

    Type *cur = segment_type(s, sym, type_seg, scope, node->token);
    for (size_t i = 1; i < n; i++) {
        PathSegment *seg = (PathSegment *)array_get(parts, i);
        Token tok = (seg->tok.start && seg->tok.length) ? seg->tok : node->token;
        /* `.` follows a value, `::` follows a type. (A value receiver keeps
           both: `v::static_fn` calls the static without the receiver.) */
        if (sym->kind == SYM_TYPE && !seg->is_static) {
            sema_error(s, tok, "use '::' to access a member of type '%s'",
                       sym->name);
            node->type = s->types.unknown;
            return s->types.unknown;
        }
        if (!cur || !cur->members) {
            const char *tname = (cur && cur->name) ? cur->name : "value";
            sema_error(s, tok, "type '%s' has no member '%s'", tname, seg->name);
            cur = s->types.unknown;
            break;
        }
        Symbol *m = scope_lookup_local(cur->members, seg->name);
        if (!m) {
            const char *tname = (cur && cur->name) ? cur->name : "value";
            sema_error(s, tok, "type '%s' has no member '%s'", tname, seg->name);
            cur = s->types.unknown;
            break;
        }
        if (seg->is_static != m->is_static) {
            sema_error(s, tok, "use '%s' to access %s member '%s'",
                       m->is_static ? "::" : ".", m->is_static ? "a static" : "an instance", seg->name);
            return node->type = s->types.unknown;
        }
        array_push(node->sema.syms, &m);
        sym = m;
        cur = segment_type(s, m, seg, scope, node->token);
    }

    node->sym = sym;
    node->type = cur;
    return cur;
}

/* True when `sym` is a **method**: a non-static member function whose first
   parameter takes the receiver. Reading one from a receiver binds it
   (`plans/bound_method_values.md`); a member declared with a plain function
   type is a plain function, not a method (`plans/done/plain_function_members.md`). */
static bool is_method(Sema *s, Symbol *sym, Type *owner) {
    if (!sym || !owner || sym->is_static || sym->is_generic || !sym->is_method) return false;
    if (!sym->init) return false;
    Type *t = sym->type;
    if (!t || t->kind != TYPE_FUNC || t->param_count < 1) return false;
    return sym->is_method && assignable(s, t->params[0], owner);
}

/* The type of a bound method value: the method's own, minus the receiver. */
static Type *bound_method_type(Sema *s, Type *mt) {
    return type_func_modes(&s->types, mt->params + 1, mt->param_moves ? mt->param_moves + 1 : NULL, mt->param_count - 1, mt->ret);
}

/* The type of the receiver a bound method value is read from: the path's
   prefix, or the object under construction for a bare member name. */
static Type *bound_receiver_type(Sema *s, ASTNode *node) {
    Array *syms = node->sema.syms;
    size_t n = syms ? array_length(syms) : 0;
    if (n >= 2) {
        Symbol *recv = *(Symbol **)array_get(syms, n - 2);
        return recv ? recv->type : NULL;
    }
    return s->cur_owner;
}

/* The method `name` on `owner` a value read resolves to: exactly one candidate
   whose receiver fits. Several is ambiguous — a value read has no arguments to
   pick an overload by — and none means it is not a method. */
static Symbol *pick_method(Sema *s, Type *owner, const char *name, Token at) {
    if (!owner || !owner->members || !name) return NULL;
    Array *all = arena_array_new(s->arena, sizeof(Symbol *));
    collect_scope_symbols(owner->members, name, all);
    Symbol *found = NULL;
    size_t matches = 0;
    for (size_t i = 0; i < array_length(all); i++) {
        Symbol *sym = *(Symbol **)array_get(all, i);
        if (!is_method(s, sym, owner)) continue;
        found = sym;
        matches++;
    }
    if (matches > 1) {
        sema_error(s, at, "'%s' is overloaded; a method value cannot pick one", name);
        return NULL;
    }
    return found;
}

/* Mark `node` as a bound method value and give it the bound type. The explicit
   `Type::method` form stays unbound — it is the function itself, which is what
   `Type::method(value, args)` needs. */
static bool bind_method(Sema *s, ASTNode *node, Symbol *sym, Type *owner,
                        const char *name, Scope *scope) {
    if (s->in_callee) return false;   /* a call is not a value read */
    if (node->kind == AST_MEMBER_ACCESS) {
        if (node->as.member_access.is_static) return false;
    } else {
        Array *parts = node->as.path.parts;
        size_t n = array_length(parts);
        if (n > 0 && ((PathSegment *)array_get(parts, n - 1))->is_static) return false;
    }
    if (sym && sym->is_generic && sym->is_method && node->kind == AST_PATH) {
        PathSegment *last = array_back(node->as.path.parts);
        if (!last->type_args) {
            sema_error(s, node->token, "a generic method value requires explicit type arguments");
            return false;
        }
        Array *names = sym->decl->as.func.type_params;
        Array *args = resolve_type_arg_list(s, sym->name, names, array_length(names), sym->decl->has_type_pack, last->type_args, scope, node->token);
        if (!args) return false;
        Type *saved_access = s->access_owner;
        s->access_owner = sym->declaring_type;
        Symbol *specialized = instantiate_func(s, sym, args, sym->declaring_type, node->token);
        s->access_owner = saved_access;
        register_virtual_method(s, sym, specialized, args, node->token);
        if (!specialized) return false;
        node->sema.bound_method = true;
        node->sym = specialized;
        node->type = bound_method_type(s, specialized->type);
        return true;
    }
    if (!is_method(s, sym, owner)) return false;
    Symbol *m = pick_method(s, owner, name, node->token);
    if (!m) return false;
    node->sema.bound_method = true;
    node->sym = m;
    node->type = bound_method_type(s, m->type);
    return true;
}

/* ------------------------------------------------------------------ */
/* Assignability / promotion                                          */
/* ------------------------------------------------------------------ */

/* Numeric coercion is width-based: a value fits a target if the target is
   at least as wide. Signedness only matters for arithmetic (see promote). */
static bool is_void_type(Type *t) {
    return t && !t->referent && t->kind == TYPE_VOID;
}

static bool assignable(Sema *s, Type *target, Type *value) {
    if (!target || !value) return true;
    if (target == value) return true;
    if (type_is_storage_reference(target)) return value->kind == TYPE_NULL;
    if (type_is_storage_reference(value)) return false;
    if (target->referent) target = target->referent;
    if (value->referent) value = value->referent;
    if (target == value) return true;
    if (target->kind == TYPE_UNKNOWN || value->kind == TYPE_UNKNOWN) return true;
    if (target->kind == TYPE_OBJ && value->kind == TYPE_OBJ && type_is_subtype(value, target)) return true;
    /* `void` is not a value: only a `void` expression fits a `void` target
       (`return f()` inside a `-> void` function). */
    if (value->kind == TYPE_VOID) return target->kind == TYPE_VOID;
    /* `null` fits any tagged type; nothing but `null` fits the `null` type. */
    if (value->kind == TYPE_NULL) return type_is_tagged(target) || target->kind == TYPE_CFUNC;
    if (target->kind == TYPE_NULL) return value->kind == TYPE_NULL;
    /* The open base `object`: any *tagged* value fits it, and only a tagged
       one — the slot is a pointer, so a packed value (a scalar or an
       aggregate) cannot be stored in it. Identity, like `is_nominal_obj`: it
       is one built-in type, not a name. */
    if (target == s->types.object) return type_is_tagged(value);
    /* An enum target accepts only its own constants (not a bare int). */
    if (target->kind == TYPE_ENUM) return value->kind == TYPE_ENUM && target == value;
    /* An enum value is assignable to its underlying type. */
    if (value->kind == TYPE_ENUM) return assignable(s, target, value->base);
    if (is_numeric(target) && is_numeric(value)) {
        if (target->is_bool || value->is_bool) return true;
        bool tf = is_float_type(target);
        bool vf = is_float_type(value);
        if (tf && vf) return true;                          /* float <-> double */
        if (tf && !vf) return target->size >= value->size;  /* int -> float */
        if (!tf && vf) return false;                        /* float -> int is lossy */
        return int_nests(target, value);                    /* value-preserving only */
    }
    if (target->kind == TYPE_ARRAY && value->kind == TYPE_ARRAY) {
        if (target->base != value->base && (target->base->is_bool || value->base->is_bool)) return false;
        if (is_numeric(target->base) && is_numeric(value->base) && type_size(target->base) != type_size(value->base)) return false;
        /* A known length must match; 0 means unknown (growable). */
        if (target->size != 0 && value->size != 0 && target->size != value->size) return false;
        if (!!target->base->referent != !!value->base->referent) return false;
        if (target->base != value->base &&
            (type_is_subtype(value->base, target->base) || type_is_subtype(target->base, value->base))) return false;
        return assignable(s, target->base, value->base);
    }
    if (target->kind == TYPE_FUNC && value->kind == TYPE_FUNC && (target->c_variadic || value->c_variadic)) return false;
    /* Function types are structural: same arity, and each parameter and the
       return type assignable (lenient, matching numeric coercion). */
    if (target->kind == TYPE_FUNC && value->kind == TYPE_FUNC) {
        if (target->param_count != value->param_count ||
            type_owns_value(target->ret) != type_owns_value(value->ret)) return false;
        for (size_t i = 0; i < target->param_count; i++)
            if ((target->params[i] != value->params[i] && (target->params[i]->is_bool || value->params[i]->is_bool)) ||
                (is_numeric(target->params[i]) && is_numeric(value->params[i]) && type_size(target->params[i]) != type_size(value->params[i])) ||
                type_param_moves(target, i) != type_param_moves(value, i) ||
                (target->params[i] != value->params[i] &&
                 (type_is_subtype(target->params[i], value->params[i]) || type_is_subtype(value->params[i], target->params[i]))) ||
                !assignable(s, target->params[i], value->params[i])) return false;
        if (target->ret != value->ret &&
            (type_is_subtype(target->ret, value->ret) || type_is_subtype(value->ret, target->ret))) return false;
        if (target->ret != value->ret && (target->ret->is_bool || value->ret->is_bool)) return false;
        if (is_numeric(target->ret) && is_numeric(value->ret) && type_size(target->ret) != type_size(value->ret)) return false;
        return assignable(s, target->ret, value->ret);
    }
    return false;
}

static Type *promote(Sema *s, Type *a, Type *b, Token tok) {
    if (!a || !b) return s->types.unknown;
    if (a->kind == TYPE_UNKNOWN || b->kind == TYPE_UNKNOWN) return s->types.unknown;
    if ((tok.kind == TOKEN_PERCENT || tok.kind == TOKEN_AMP || tok.kind == TOKEN_PIPE ||
         tok.kind == TOKEN_CARET) &&
        (is_float_type(a) || is_float_type(b))) {
        sema_error(s, tok, "'%.*s' needs integer operands", (int)tok.length, tok.start);
        return s->types.unknown;
    }
    if (a->is_bool && b->is_bool) return s->types.int_type;
    if (a->is_bool && is_numeric(b)) return !b->is_float && b->size < 4 ? s->types.int_type : b;
    if (b->is_bool && is_numeric(a)) return !a->is_float && a->size < 4 ? s->types.int_type : a;
    if (a == b) return a;
    if (is_numeric(a) && is_numeric(b)) {
        bool af = is_float_type(a);
        bool bf = is_float_type(b);
        if (af || bf) {
            if (af && bf) return a->size >= b->size ? a : b;
            Type *f = af ? a : b;
            Type *i = af ? b : a;
            /* Widen to double when the integer is wider than the float. */
            if (i->size > f->size) return s->types.double_type;
            return f;
        }
        if (int_nests(a, b)) return a;
        if (int_nests(b, a)) return b;
        char an[64], bn[64];
        type_str(a, an, sizeof(an));
        type_str(b, bn, sizeof(bn));
        sema_error(s, tok, "cannot mix '%s' and '%s'; convert one side explicitly",
                   an, bn);
        return s->types.unknown;
    }
    return s->types.unknown;
}

/* ------------------------------------------------------------------ */
/* Function type construction                                         */
/* ------------------------------------------------------------------ */

/* Keep v1 defaults side-effect free; paths are verified as enum constants
   once the declaration's scope has been collected. */
static bool default_syntax(ASTNode *v) {
    if (!v) return false;
    switch (v->kind) {
        case AST_BOOL_LITERAL: case AST_NUMBER_LITERAL: case AST_STRING_LITERAL: case AST_CHAR_LITERAL:
        case AST_NULL: case AST_PATH:
            return true;
        case AST_UNARY_EXPR:
            return v->as.unary.op.kind == TOKEN_MINUS &&
                   v->as.unary.operand->kind == AST_NUMBER_LITERAL;
        default: return false;
    }
}

/* Build a function's type from its parameter list. `report` is false for a
   generic instantiation: its parameters are a clone of the declaration's, so an
   error in them was already reported where the user wrote it. */
static Type *func_type_from_params(Sema *s, Array *params, ASTNode *ret_node, Scope *scope, bool report) {
    size_t n = array_length(params);
    Type **ptypes = (Type **)arena_alloc(s->arena, sizeof(Type *) * (n ? n : 1));
    bool *moves = arena_alloc(s->arena, (n ? n : 1) * sizeof(bool));
    bool saw_default = false, saw_pack = false;
    for (size_t i = 0; i < n; i++) {
        ASTNode *p = *(ASTNode **)array_get(params, i);
        Type *pt;
        if (p->as.param.type && p->as.param.type->kind == AST_PACK_EXPANSION) {
            if (saw_pack && report) sema_error(s, p->token, "a function may have only one value parameter pack");
            saw_pack = true;
            resolve_pack(s, p->as.param.type, scope);
            pt = s->types.unknown; /* expanded in the concrete instantiation */
        } else if (p->as.param.type) {
            pt = resolve_type_node(s, p->as.param.type, scope);
        } else {
            if (report) sema_error(s, p->token, "a parameter needs a type and a name; write 'Type name'");
            pt = s->types.unknown;
        }
        if (!p->as.param.name && report)
            sema_error(s, p->token, "a parameter needs a type and a name; write 'Type name'");
        require_value_layout(s, pt, p->token);
        p->type = pt;
        ptypes[i] = pt;
        moves[i] = p->as.param.moves && type_owns_value(pt);

        p->sema.access_owner = s->access_owner;
        p->sema.default_scope = scope;
        p->sema.default_file = s->diag->file;
        if (p->as.param.default_value) {
            if (saw_pack && report) sema_error(s, p->token, "a parameter pack and its trailing parameters cannot have defaults");
            saw_default = true;
            if (report && !default_syntax(p->as.param.default_value))
                sema_error(s, p->as.param.default_value->token,
                           "a parameter default must be a literal or enum constant");
        } else if (saw_default && report) {
            sema_error(s, p->token, "a required parameter cannot follow a default parameter");
        }
    }
    Type *ret = ret_node ? resolve_type_node(s, ret_node, scope) : s->types.void_type;
    require_value_layout(s, ret, ret_node ? ret_node->token : (Token){0});

    return type_func_modes(&s->types, ptypes, moves, n, ret);
}

/* The registered signature must match the declaration: the argument block is
   laid out from it, and the native's C struct is written to match. A packed
   aggregate crosses as its raw bytes, the way a C struct would. */
static Type *native_abi_type(Sema *s, Type *type) {
    if (type_is_storage_reference(type)) return type;
    if (type->referent) return native_abi_type(s, type->referent);
    if (type->kind == TYPE_ARRAY)
        return type_array(&s->types, native_abi_type(s, type->base), type->size);
    if (type->kind == TYPE_FUNC) {
        Type **params = arena_alloc(s->arena, (type->param_count ? type->param_count : 1) * sizeof *params);
        for (size_t i = 0; i < type->param_count; i++) params[i] = native_abi_type(s, type->params[i]);
        return type->c_variadic ? type_c_variadic(&s->types, params, type->param_count, native_abi_type(s, type->ret), type->c_fixed) : type_func(&s->types, params, type->param_count, native_abi_type(s, type->ret));
    }
    return type;
}

static void check_native_signature(Sema *s, Type *ft, Token tok, int id, bool allow_free) {
    if (!ft || ft->kind != TYPE_FUNC) return;
    ft = native_abi_type(s, ft);
    if (id >= 0 && id == declaration_find(s, "ob_free") && !allow_free) {
        sema_error(s, tok, "use object::free to release an owned value");
        return;
    }
    if (is_private_release(s, id)) {
        bool prelude = false;
        for (size_t i = 0; i < array_length(s->programs); i++) {
            ProgramUnit *unit = *(ProgramUnit **)array_get(s->programs, i);
            if (unit->is_prelude && strcmp(unit->file, s->diag->file) == 0) {
                prelude = true;
                break;
            }
        }
        if (!prelude) {
            sema_error(s, tok, "unchecked release is private to the prelude");
            return;
        }
    }

    /* The registered signature must match the declaration: the argument block
       is laid out from it, and the native's C struct is written to match. */
    const char *want = declaration_signature(s, id);
    if (!want) return;
    char got[256];
    type_str(ft, got, sizeof(got));
    if (strcmp(want, got) != 0)
        sema_error(s, tok, "native '%s' is registered as %s, not %s",
                   declaration_name(s, id), want, got);
    const NativeDecl *declaration = native_catalog_at(&s->natives, id);
    if (declaration && declaration->abi_hash &&
        type_native_abi_hash(s->arena, ft) != declaration->abi_hash)
        sema_error(s, tok, "native '%s' ABI layout does not match its declaration", declaration->name);
}

/* ------------------------------------------------------------------ */
/* Phase A0: load imports and register all type names                 */
/* ------------------------------------------------------------------ */

static void collect_types(Sema *s, ASTNode *program, const char *dir);

/* Load an already-resolved file: parse it and collect its types. `from_tok`
   describes the `use` that pulled it in (line 0 = not from a `use`, e.g. the
   prelude). */
static void load_resolved(Sema *s, const char *resolved, Token from_tok) {
    for (size_t i = 0; i < array_length(s->loaded); i++) {
        char *seen = *(char **)array_get(s->loaded, i);
        if (strcmp(seen, resolved) == 0) return; /* pragma once */
    }
    size_t rl = strlen(resolved);
    char *stored = (char *)arena_alloc(s->arena, rl + 1);
    memcpy(stored, resolved, rl + 1);
    array_push(s->loaded, &stored);

    char *src = source_read(s, resolved);
    if (!src) {
        diag_error(s->diag, from_tok, "cannot read import \"%s\"", resolved);
        s->had_error = true;
        return;
    }
    /* The unit's source lives as long as the frontend cycle (its diagnostics
       point into it); the arena releases it with everything else. */
    arena_track_free(s->arena, src);

    const char *saved_file = s->diag->file;
    const char *saved_src = s->diag->source;
    if (from_tok.line > 0) diag_push_include(s->diag, saved_file, from_tok.line);
    diag_set_source(s->diag, resolved, src);

    Lexer lexer;
    lexer_init(&lexer, src);
    Parser parser;
    parser_init(&parser, &lexer, s->arena, s->diag);
    ASTNode *prog = parse_program(&parser);
    if (parser.had_error) {
        s->had_error = true;
        diag_set_source(s->diag, saved_file, saved_src);
        if (from_tok.line > 0) diag_pop_include(s->diag);
        return;
    }

    ProgramUnit *u = (ProgramUnit *)arena_alloc(s->arena, sizeof(ProgramUnit));
    u->program = prog;
    u->file = resolved;
    u->source = src;
    u->is_prelude = s->loading_prelude;
    /* Collect this file's types first: that loads its `use`s, which are pushed
       ahead of it, so a file is compiled after everything it imports. */
    collect_types(s, prog, path_dir(resolved, s->arena));
    u->type_count = array_length(s->global->symbols);
    array_push(s->programs, &u);

    diag_set_source(s->diag, saved_file, saved_src);
    if (from_tok.line > 0) diag_pop_include(s->diag);
}

static void load_use(Sema *s, ASTNode *use_node, const char *dir) {
    const char *rel = use_node->as.use.path;
    Token tok = use_node->token;

    /* An import is relative to the file that writes it — never to the working
       directory — and normalized so pragma-once sees one spelling per file. */
    char *resolved = path_normalize(s->arena, path_join(s->arena, dir, rel));
    if (!source_exists(s, resolved)) {
        diag_error(s->diag, tok, "cannot resolve import \"%s\"", rel);
        s->had_error = true;
        return;
    }
    load_resolved(s, resolved, tok);
}

/* Load the prelude entry point, `core.oby`. It `use`s whatever else it needs,
   so the prelude is one file plus its imports. Always injected before the user
   script.

   The sources come from the embedded table by default. `OBY_PRELUDE_SOURCE`
   names a directory to load them from instead — an editor's LSP configuration
   sets it so prelude files resolve to real paths the editor can open and
   navigate. The override is ignored when it does not hold `core.oby`. */
static void load_prelude(Sema *s) {
    const char *root = OBY_PRELUDE_DIR;
    const char *override = getenv("OBY_PRELUDE_SOURCE");
    if (override && override[0] && source_exists(s, path_join(s->arena, override, "core.oby")))
        root = override;
    char *path = path_normalize(s->arena, path_join(s->arena, root, "core.oby"));
    Token tok;
    tok.kind = TOKEN_EOF;
    tok.start = path;
    tok.length = strlen(path);
    tok.line = 0;
    tok.message = NULL;
    s->loading_prelude = true;
    load_resolved(s, path, tok);
    s->loading_prelude = false;
}

static Symbol *resolve_path_symbol(Array *parts, size_t count, Scope *scope);

/* A single uppercase letter is reserved for generic type parameters (`Box<T>`,
   `Pair<A, B>`), so it cannot be defined as a type name. */
static bool type_name_is_reserved(Sema *s, const char *name, Token at) {
    if (name && name[0] >= 'A' && name[0] <= 'Z' && name[1] == '\0') {
        sema_error(s, at, "type name '%s' is reserved for generic parameters", name);
        return true;
    }
    return false;
}

/* The qualified name of a type declared at `path` (`io::Open`), or NULL when
   the path is a single segment (the type's own name is enough). */
static const char *qualified_name(Sema *s, ASTNode *path) {
    if (!path || path->kind != AST_PATH) return NULL;
    Array *parts = path->as.path.parts;
    size_t n = array_length(parts);
    if (n < 2) return NULL;
    size_t len = 0;
    for (size_t i = 0; i < n; i++) {
        PathSegment *seg = (PathSegment *)array_get(parts, i);
        len += strlen(seg->name) + (i ? 2 : 0);
    }
    char *buf = (char *)arena_alloc(s->arena, len + 1);
    if (!buf) return NULL;
    buf[0] = '\0';
    for (size_t i = 0; i < n; i++) {
        PathSegment *seg = (PathSegment *)array_get(parts, i);
        if (i) strncat(buf, "::", len - strlen(buf));
        strncat(buf, seg->name, len - strlen(buf));
    }
    return buf;
}

/* The type a declaration's namespace prefix names (`A::B` of `A::B::C`), with
   a diagnostic naming the segment that failed. NULL on error. This is what
   makes `Type::Name = type { ... }` (and `struct`) a static member type;
   `Type::Name = enum` had the only qualified form before
   (`plans/qualified_type_declarations.md`). */
static Type *resolve_decl_prefix(Sema *s, Array *parts, size_t count, Token at) {
    Type *cur = NULL;
    for (size_t i = 0; i < count; i++) {
        PathSegment *seg = (PathSegment *)array_get(parts, i);
        Symbol *sym = i == 0
                          ? scope_lookup(s->global, seg->name)
                          : (cur && cur->members
                                 ? scope_lookup_local(cur->members, seg->name)
                                 : NULL);
        if (!sym) {
            sema_error(s, at, "unknown type '%s'", seg->name);
            return NULL;
        }
        if (sym->kind != SYM_TYPE) {
            sema_error(s, at, "'%s' is not a type", seg->name);
            return NULL;
        }
        cur = segment_type(s, sym, seg, s->global, at);
        if (!cur || cur->kind == TYPE_UNKNOWN) return NULL;
    }
    return cur;
}

/* `NAME = struct BASE[N] { alias = NAME[K] }` defines a packed type: `N`
   elements of `BASE`, byte-tight. The body is optional; each entry maps a
   member name to an element index. */
static void collect_enum_members(Sema *s, ASTNode *stmt, Scope *scope);
static void resolve_enum_layout(Sema *s, Type *type) {
    if (type && !type->referent && type->kind == TYPE_ENUM && type->base == s->types.unknown && type->definition)
        collect_enum_members(s, type->definition, type->members->parent ? type->members->parent : s->global);
}
static void collect_packed_def(Sema *s, ASTNode *stmt) {
    ASTNode *target = stmt->as.packed_def.target;
    if (!target || target->kind != AST_PATH) return;
    Array *parts = target->as.path.parts;
    size_t n = array_length(parts);
    if (n == 0) return;
    const char *name = ((PathSegment *)array_get(parts, n - 1))->name;
    if (type_name_is_reserved(s, name, target->token)) return;
    /* `Type::Name = struct ...` defines a static member type, like `type`. */
    Scope *scope = s->global;
    if (n > 1) {
        Type *owner = resolve_decl_prefix(s, parts, n - 1, target->token);
        if (!owner || !owner->members) return;
        scope = owner->members;
    }
    if (scope_lookup_local(scope, name)) {
        sema_error(s, target->token, "cannot redefine '%s'", name);
        return;
    }

    if (stmt->as.packed_def.fields) {
        Array *fields = stmt->as.packed_def.fields;
        size_t count = array_length(fields);
        if (!count) {
            sema_error(s, stmt->token, "struct type '%s' must have at least one field", name);
            return;
        }
        Type *t = type_new(&s->types, TYPE_PACKED, name);
        t->packed_fields = arena_array_new(s->arena, sizeof(Symbol *));
        t->alignment = 1;
        t->qual_name = qualified_name(s, target);
        stmt->type = t;
        for (size_t i = 0; i < count; i++) {
            ASTNode *field = *(ASTNode **)array_get(fields, i);
            Type *ft = resolve_type_node(s, field->as.param.type, s->global);
            resolve_enum_layout(s, ft);
            if (!ft || (!ft->referent &&
                ft->kind != TYPE_PACKED && ft->kind != TYPE_ENUM && ft->kind != TYPE_CFUNC) || ft == t) {
                sema_error(s, field->token, "struct fields require an inline value type");
                continue;
            }
            const char *fname = field->as.param.name;
            if (scope_lookup_local(t->members, fname)) {
                sema_error(s, field->token, "duplicate struct field '%s'", fname);
                continue;
            }
            size_t align = type_align(ft);
            if (align > t->alignment) t->alignment = align;
            if (align - 1 > SIZE_MAX - t->size) {
                sema_error(s,field->token,"struct layout size overflow"); continue;
            }
            size_t off = (t->size + align - 1) / align * align;
            if (type_size(ft) > PTRDIFF_MAX || off > (size_t)PTRDIFF_MAX - type_size(ft)) {
                sema_error(s, field->token, "struct layout exceeds addressable size");
                continue;
            }
            Symbol *member = scope_define(s->arena, t->members, fname, ft, SYM_MEMBER, false);
            member->declaring_type = t;
            member->is_private = field->is_private;
            member->slot = (ptrdiff_t)off;
            member->decl_tok = field->token;
            field->sym = member;
            field->type = ft;
            array_push(t->packed_fields, &member);
            t->count++;
            t->size = off + type_size(ft);
        }
        if (t->alignment - 1 > (size_t)PTRDIFF_MAX - t->size)
            sema_error(s,stmt->token,"struct layout alignment overflow");
        else t->size = (t->size + t->alignment - 1) / t->alignment * t->alignment;
        Symbol *tsym = scope_define(s->arena, scope, name, t, SYM_TYPE, n > 1);
        sym_tok(tsym, target->token);
        t->decl_sym = tsym;
        return;
    }

    ASTNode *elem_node = stmt->as.packed_def.element;
    Type *elem = resolve_type_node(s, elem_node, s->global);
    resolve_enum_layout(s, elem);
    if (!elem || elem->kind == TYPE_UNKNOWN) return;
    if (!type_is_storage_reference(elem) && elem->kind != TYPE_PACKED && elem->kind != TYPE_ENUM && elem->kind != TYPE_CFUNC) {
        sema_error(s, stmt->token, "struct element type must be an inline value, got '%s'", elem->name);
        return;
    }

    size_t count = stmt->as.packed_def.count;
    if (count == 0) {
        sema_error(s, stmt->token, "struct type '%s' must have at least one element", name);
        return;
    }
    if (type_size(elem) && count > (size_t)PTRDIFF_MAX / type_size(elem)) {
        sema_error(s,stmt->token,"struct layout size overflow for '%s'",name);
        return;
    }

    Type *t = type_packed_aggregate(&s->types, name, elem, count);
    t->qual_name = qualified_name(s, target);
    stmt->type = t;
    Symbol *tsym = scope_define(s->arena, scope, name, t, SYM_TYPE, n > 1);
    sym_tok(tsym, target->token);
    t->decl_sym = tsym;

    /* Member aliases: `x = NAME[0]` maps `x` to element 0. */
    ASTNode *body = stmt->as.packed_def.body;
    if (!body || body->kind != AST_TABLE_LITERAL) return;
    Array *fields = body->as.table.fields;
    for (size_t i = 0; i < array_length(fields); i++) {
        ASTNode *field = *(ASTNode **)array_get(fields, i);
        if (!field) continue;
        if (field->kind == AST_MEMBER_ASSIGN && field->as.member_assign.is_static) continue;
        const char *mname = field->kind == AST_ASSIGN
                                ? simple_path_name(field->as.assign.target) : NULL;
        ASTNode *value = field->kind == AST_ASSIGN ? field->as.assign.value : NULL;
        if (!mname || !value || value->kind != AST_INDEX ||
            value->as.index.target->kind != AST_PATH) {
            sema_error(s, field->token, "struct member aliases look like 'name = %s[index]'", name);
            continue;
        }
        long long v;
        if (!int_const_value(value->as.index.index, &v)) {
            sema_error(s, value->token, "struct member index must be an integer literal");
            continue;
        }
        if (v < 0 || (size_t)v >= count) {
            sema_error(s, value->token, "index %lld is out of range for '%s' (%zu elements)",
                       v, name, count);
            continue;
        }
        long index = (long)v;
        Symbol *isym = resolve_path_symbol(value->as.index.target->as.path.parts,
                                           array_length(value->as.index.target->as.path.parts),
                                           s->global);
        if (!isym || isym->kind != SYM_TYPE || isym->type != t) {
            sema_error(s, value->token, "struct member alias must index '%s'", name);
            continue;
        }
        Symbol *sym = scope_define(s->arena, t->members, mname, elem, SYM_MEMBER, false);
        if (sym) {
            sym->slot = (ptrdiff_t)index;
            sym->decl_tok = field->token;
            member_visibility(s, sym, field, t);
        }
        value->sema.const_index = index;
        value->sema.has_const_index = true;
        field->type = elem;
        field->sym = sym;
    }
}

static Type *resolve_prefix_type(Sema *s, Array *parts, size_t count, Scope *scope,
                                 Token at);

/* A type parameter list must be unique, and must not reuse a name that is
   already in scope — the same rule a variable follows for type names. Validated
   where the declaration is registered, so "in scope" means what is declared
   before it (a later type named `T` does not clash). */
static void validate_type_params(Sema *s, Token at, Array *params) {
    for (size_t i = 0; i < array_length(params); i++) {
        const char *pn = *(char **)array_get(params, i);
        for (size_t j = 0; j < i; j++) {
            if (strcmp(pn, *(char **)array_get(params, j)) == 0) {
                sema_error(s, at, "duplicate type parameter '%s'", pn);
                break;
            }
        }
        if (scope_lookup_local(s->global, pn))
            sema_error(s, at, "cannot reuse the name '%s' as a type parameter", pn);
    }
}

/* Declaration-time check for a generic alias (`plans/done/function_type_aliases.md`):
   the aliased type is not built — its parameters have no arguments yet — but
   every type name on the right side must be a parameter or a known type,
   `Name<...>` must match the target's arity, and the alias must not name
   itself. Resolving it would build placeholder instantiations, so this walks
   the type syntax instead. */
static void check_alias_type_names(Sema *s, ASTNode *node, Scope *params, Symbol *self) {
    if (!node) return;

    if (node->kind == AST_PACK_EXPANSION) {
        resolve_pack(s, node, params);
        return;
    }

    if (node->kind == AST_ARRAY_TYPE) {
        check_alias_type_names(s, node->as.array_type.element, params, self);
        return;
    }
    if (node->kind == AST_FUNC_TYPE) {
        Array *ps = node->as.func_type.params;
        for (size_t i = 0; i < array_length(ps); i++)
            check_alias_type_names(s, *(ASTNode **)array_get(ps, i), params, self);
        check_alias_type_names(s, node->as.func_type.ret, params, self);
        return;
    }
    if (node->kind != AST_PATH) return;

    Array *parts = node->as.path.parts;
    if (array_length(parts) == 0) return;
    PathSegment *first = (PathSegment *)array_get(parts, 0);
    if ((!strcmp(first->name, "ref") || !strcmp(first->name, "cfunc")) && first->type_args) {
        if (array_length(first->type_args) != 1) sema_error(s, node->token, "ref<T> requires one type argument");
        for (size_t i = 0; i < array_length(first->type_args); i++)
            check_alias_type_names(s, *(ASTNode **)array_get(first->type_args, i), params, self);
        return;
    }
    Symbol *sym = scope_lookup(params, first->name);
    if (!sym || sym->kind != SYM_TYPE) {
        sema_error(s, node->token, "unknown type '%s'", first->name);
        return;
    }
    if (self && sym == self) {
        sema_error(s, node->token, "alias '%s' cannot refer to itself", first->name);
        return;
    }
    Type *t = sym->type;
    if (t && t->is_type_pack) {
        sema_error(s, node->token, "a type parameter pack must be expanded with '...'");
        return;
    }
    if (t && t->origin) t = t->origin;
    bool generic = t && t->is_template;
    if (first->type_args) {
        if (!generic) {
            sema_error(s, node->token, "'%s' is not generic", first->name);
        } else {
            size_t want = array_length(t->type_params);
            size_t got = array_length(first->type_args);
            bool expands = false;
            for (size_t i = 0; i < got; i++)
                if ((*(ASTNode **)array_get(first->type_args, i))->kind == AST_PACK_EXPANSION) expands = true;
            if (!expands && (t->has_type_pack ? got + 1 < want : want != got))
                sema_error(s, node->token,
                           "'%s' expects %zu type argument%s, got %zu", first->name,
                           want, want == 1 ? "" : "s", got);
        }
        for (size_t i = 0; i < array_length(first->type_args); i++)
            check_alias_type_names(s, *(ASTNode **)array_get(first->type_args, i),
                                   params, self);
        return;
    }
    if (generic)
        sema_error(s, node->token, "'%s' expects type arguments ('%s<...>')",
                   first->name, first->name);
    /* Deeper segments (`A::B`) are left to resolution. */
}

/* Member enums belong to the type namespace, never to an instance's fields. */
static void collect_table_enums(Sema *s, ASTNode *table, Type *owner) {
    if (!table || !owner || !owner->members) return;
    Array *fields = table->as.table.fields;
    for (size_t i = 0; i < array_length(fields); i++) {
        ASTNode *field = *(ASTNode **)array_get(fields, i);
        if (!field || field->kind != AST_ENUM_DEF || field->type) continue;
        if (!owner_is_declared(s, owner)) {
            sema_error(s, field->token, "a member enum needs a named type body");
            continue;
        }
        ASTNode *target = field->as.enum_def.target;
        const char *name = simple_path_name(target);
        if (!name) {
            sema_error(s, field->token, "a member enum needs a simple name");
            continue;
        }
        if (type_name_is_reserved(s, name, target->token)) continue;
        if (scope_lookup_local(owner->members, name)) {
            sema_error(s, target->token, "cannot redefine '%s'", name);
            continue;
        }
        Type *et = type_enum(&s->types, name, s->types.unknown);
        const char *prefix = owner->qual_name ? owner->qual_name : owner->name;
        size_t len = strlen(prefix) + strlen(name) + 3;
        char *qualified = arena_alloc(s->arena, len);
        snprintf(qualified, len, "%s::%s", prefix, name);
        et->qual_name = qualified;
        et->decl_tok = target->token;
        field->type = et;
        Symbol *sym = scope_define(s->arena, owner->members, name, et, SYM_TYPE, true);
        sym_tok(sym, target->token);
        et->decl_sym = sym;
        field->sym = sym;
        member_visibility(s, sym, field, owner);
    }
}

static void collect_types(Sema *s, ASTNode *program, const char *dir) {
    Array *stmts = program->as.program.stmts;
    for (size_t i = 0; i < array_length(stmts); i++) {
        ASTNode *stmt = *(ASTNode **)array_get(stmts, i);
        if (!stmt) continue;

        if (stmt->kind == AST_USE) {
            load_use(s, stmt, dir);
            if (s->had_error) return; /* a failed import is fatal */
        } else if (stmt->kind == AST_EXTERN_BLOCK) {
            Scope *saved = s->global;
            const char *name = stmt->as.extern_block.name;
            Type *owner = NULL;
            if (name) {
                if (type_name_is_reserved(s, name, stmt->token)) continue;
                if (scope_lookup_local(saved, name)) {
                    sema_error(s, stmt->token, "cannot redefine '%s'", name);
                    continue;
                }
                owner = type_obj(&s->types, name);
                owner->is_namespace = true;
                owner->decl_tok = stmt->token;
                stmt->type = owner;
                stmt->sym = scope_define(s->arena, saved, name, owner, SYM_TYPE, false);
                stmt->sym->decl = stmt;
                stmt->sym->decl_file = s->diag->file;
                sym_tok(stmt->sym, stmt->token);
                owner->decl_sym = stmt->sym;
                owner->members->parent = saved;
                s->global = owner->members;
            }
            ASTNode unit = {0};
            unit.kind = AST_PROGRAM;
            unit.as.program.stmts = stmt->as.extern_block.declarations;
            collect_types(s, &unit, dir);
            if (owner) for (size_t j = 0; j < array_length(unit.as.program.stmts); j++) {
                ASTNode *decl = *(ASTNode **)array_get(unit.as.program.stmts, j);
                if (!decl || !decl->type) continue;
                Symbol *symbol = decl->type->decl_sym;
                if (symbol && (decl->kind == AST_PACKED_DEF || decl->kind == AST_ENUM_DEF || (decl->kind == AST_TYPE_ALIAS && decl->as.type_alias.incomplete))) {
                    size_t length = strlen(name) + strlen(symbol->name) + 3;
                    char *qualified = arena_alloc(s->arena, length);
                    snprintf(qualified, length, "%s::%s", name, symbol->name);
                    decl->type->qual_name = qualified;
                    symbol->is_static = true;
                }
                if (decl->kind == AST_TYPE_ALIAS) {
                    Symbol *alias = scope_lookup_local(s->global, decl->as.type_alias.name);
                    if (alias) alias->is_static = true;
                }
            }
            s->global = saved;
        } else if (stmt->kind == AST_TYPE_ALIAS && stmt->as.type_alias.incomplete) {
            const char *name = stmt->as.type_alias.name;
            if (type_name_is_reserved(s, name, stmt->token)) continue;
            if (scope_lookup_local(s->global, name)) { sema_error(s, stmt->token, "cannot redefine '%s'", name); continue; }
            Type *type = type_new(&s->types, TYPE_INCOMPLETE, name);
            stmt->type = type;
            Symbol *symbol = scope_define(s->arena, s->global, name, type, SYM_TYPE, false);
            symbol->decl = stmt; symbol->decl_file = s->diag->file;
            sym_tok(symbol, stmt->token); type->decl_sym = symbol; stmt->sym = symbol;
        } else if (stmt->kind == AST_PACKED_DEF) {
            collect_packed_def(s, stmt);
        } else if (stmt->kind == AST_TYPE_DEF) {
            ASTNode *target = stmt->as.type_def.target;
            if (!target || target->kind != AST_PATH) continue;
            Array *parts = target->as.path.parts;
            size_t n = array_length(parts);
            if (n == 0) continue;
            const char *name = ((PathSegment *)array_get(parts, n - 1))->name;
            if (type_name_is_reserved(s, name, target->token)) continue;
            /* `Type::Name = type { ... }` defines a static member type.
               (`plans/qualified_type_declarations.md`.) */
            Scope *scope = s->global;
            if (n > 1) {
                Type *owner = resolve_decl_prefix(s, parts, n - 1, target->token);
                if (!owner || !owner->members) continue;
                scope = owner->members;
            }
            if (scope_lookup_local(scope, name)) {
                sema_error(s, target->token, "cannot redefine '%s'", name);
                continue;
            }
            Array *params = stmt->as.type_def.type_params;
            if (params && array_length(params) > 0) {
                if (n > 1) {
                    /* `plans/issues/language/13-qualified-generic-types.md` */
                    sema_error(s, target->token,
                               "a generic type must be declared at the top level");
                    continue;
                }
                /* A generic declaration: a template with no members until it is
                   instantiated (`plans/done/generics.md` Phase 3). */
                Type *t = type_template(&s->types, name, params);
                if (!t) continue;
                t->has_type_pack = stmt->has_type_pack;
                t->inst_body = stmt->as.type_def.body;
                t->definition = stmt;
                t->super_node = stmt->as.type_def.super_type;
                t->src_file = s->diag->file;
                t->src_source = s->diag->source;
                t->callback_handle = s->loading_prelude && !strcmp(name, "Callback");
                t->thread_handle = s->loading_prelude && !strcmp(name, "Thread");
                t->thread_outcome = s->loading_prelude && !strcmp(name, "ThreadOutcome");
                stmt->type = t;
                t->decl_tok = target->token;
                Symbol *sym = scope_define(s->arena, s->global, name, t, SYM_TYPE, false);
                sym_tok(sym, target->token);
                t->decl_sym = sym;
                validate_type_params(s, stmt->token, params);
                continue;
            }
            if (params) {
                sema_error(s, stmt->token, "'type<>' needs at least one type parameter");
                /* fall through, so `Box` stays usable as a plain type */
            }
            Type *t = type_obj(&s->types, name);
            t->definition = stmt;
            t->super_node = stmt->as.type_def.super_type;
            t->src_file = s->diag->file;
            t->src_source = s->diag->source;
            t->qual_name = qualified_name(s, target);
            stmt->type = t;
            t->decl_tok = target->token;
            Symbol *sym = scope_define(s->arena, scope, name, t, SYM_TYPE, n > 1);
            sym_tok(sym, target->token);
            t->decl_sym = sym;
            collect_table_enums(s, stmt->as.type_def.body, t);
        } else if (stmt->kind == AST_ASSIGN) {
            /* A generic function's parameters are validated here, with the
               types: this pass runs before the later units' globals are
               registered, so "fresh" means the same as for a generic type. */
            ASTNode *gvalue = stmt->as.assign.value;
            if (gvalue && gvalue->kind == AST_FUNC_LITERAL && gvalue->as.func.type_params)
                validate_type_params(s, stmt->token, gvalue->as.func.type_params);
        } else if (stmt->kind == AST_ENUM_DEF) {
            ASTNode *target = stmt->as.enum_def.target;
            if (!target || target->kind != AST_PATH) continue;
            Array *parts = target->as.path.parts;
            size_t n = array_length(parts);
            if (n == 0) continue;
            const char *name = ((PathSegment *)array_get(parts, n - 1))->name;
            if (type_name_is_reserved(s, name, target->token)) continue;
            /* The underlying type is inferred from the values in collect_defs. */
            Type *t = type_enum(&s->types, name, s->types.unknown);
            t->qual_name = qualified_name(s, target);
            stmt->type = t;
            t->decl_tok = target->token;
            /* `Type::Name = enum { ... }` defines a static member type. */
            Scope *scope = s->global;
            if (n > 1) {
                Type *owner = resolve_prefix_type(s, parts, n - 1, s->global, target->token);
                scope = (owner && owner->members) ? owner->members : NULL;
            }
            if (!scope) continue;
            if (scope_lookup_local(scope, name)) {
                sema_error(s, target->token, "cannot redefine '%s'", name);
                continue;
            }
            Symbol *enum_symbol = scope_define(s->arena, scope, name, t, SYM_TYPE, n > 1);
            sym_tok(enum_symbol, target->token);
            t->decl_sym = enum_symbol; t->definition = stmt; t->members->parent = scope;
        }
    }

    /* Qualified nested declarations carry the enclosing type's privacy. */
    for (size_t i = 0; i < array_length(stmts); i++) {
        ASTNode *stmt = *(ASTNode **)array_get(stmts, i);
        ASTNode *target = stmt->kind == AST_TYPE_DEF ? stmt->as.type_def.target :
                          stmt->kind == AST_PACKED_DEF ? stmt->as.packed_def.target :
                          stmt->kind == AST_ENUM_DEF ? stmt->as.enum_def.target : NULL;
        if (!target || !stmt->type || target->kind != AST_PATH) continue;
        size_t n = array_length(target->as.path.parts);
        if (n > 1) {
            Type *owner = resolve_decl_prefix(s, target->as.path.parts, n - 1, target->token);
            PathSegment *last = array_get(target->as.path.parts, n - 1);
            Symbol *sym = owner && owner->members ? scope_lookup_local(owner->members, last->name) : NULL;
            member_visibility(s, sym, stmt, owner);
        } else if (stmt->is_private) {
            sema_error(s, stmt->token, "private declarations require a named type or struct owner");
        }
    }

    /* Type aliases resolve in a second pass, once every nominal type in this
       unit (and every import) is registered, so an alias may name a type
       declared later in the file. They resolve in declaration order, so an
       earlier alias is visible to a later one. The keyword-free form names a
       function type (its parser accepts nothing else); `type Name = <type>`
       (`plans/general_type_aliases.md`) names any type. A `Name<T>` alias is a
       template instead, instantiated per use (`instantiate_alias`). */
    for (size_t i = 0; i < array_length(stmts); i++) {
        ASTNode *stmt = *(ASTNode **)array_get(stmts, i);
        if (!stmt || stmt->kind != AST_TYPE_ALIAS || stmt->as.type_alias.incomplete) continue;
        const char *name = stmt->as.type_alias.name;
        if (!name) continue;
        if (type_name_is_reserved(s, name, stmt->token)) continue;
        if (scope_lookup_local(s->global, name)) {
            sema_error(s, stmt->token, "cannot redefine '%s'", name);
            continue;
        }
        Array *params = stmt->as.type_alias.type_params;
        if (params && array_length(params) > 0) {
            Type *tmpl = type_template(&s->types, name, params);
            if (!tmpl) continue;
            tmpl->has_type_pack = stmt->has_type_pack;
            stmt->type = tmpl;
            Symbol *sym = scope_define(s->arena, s->global, name, tmpl, SYM_TYPE, false);
            if (sym) {
                sym->is_alias = true;
                sym->decl = stmt;
                sym->decl_tok = stmt->token;
            }
            validate_type_params(s, stmt->token, params);
            continue;
        }
        Type *t = resolve_type_node(s, stmt->as.type_alias.type, s->global);
        if (!t || t->kind == TYPE_UNKNOWN) continue;
        stmt->type = t;
        Symbol *sym = scope_define(s->arena, s->global, name, t, SYM_TYPE, false);
        if (sym) {
            sym->is_alias = true;
            sym->decl = stmt;
            sym->decl_tok = stmt->token;
        }
    }

    /* A generic alias's right side has no meaning until its parameters are
       bound, so it is not resolved at declaration — but every type name it
       mentions is checked here, after all types and aliases are registered, so
       a typo (or a bad arity, or naming itself) is caught at the declaration
       instead of at the first use. */
    for (size_t i = 0; i < array_length(stmts); i++) {
        ASTNode *stmt = *(ASTNode **)array_get(stmts, i);
        if (!stmt || stmt->kind != AST_TYPE_ALIAS || stmt->as.type_alias.incomplete) continue;
        Array *params = stmt->as.type_alias.type_params;
        if (!params || array_length(params) == 0) continue;
        Scope *pnames = scope_new(s->arena, s->global);
        bind_type_parameters(s, pnames, params, NULL, stmt->has_type_pack);
        Symbol *self = stmt->as.type_alias.name
                           ? scope_lookup_local(s->global, stmt->as.type_alias.name)
                           : NULL;
        /* Only the symbol this declaration registered counts as `self`; after a
           redefinition error the name may be someone else's symbol. */
        if (!(self && self->is_alias && self->decl == stmt)) self = NULL;
        check_alias_type_names(s, stmt->as.type_alias.type, pnames, self);
    }
}

/* ------------------------------------------------------------------ */
/* Phase A1: register functions and members                           */
/* ------------------------------------------------------------------ */

/* Inferred nominal methods receive one named, typed synthetic parameter.
   Typed function fields stay plain callbacks; static functions never enter
   this path. The marker prevents duplicate injection during repeated checks. */
static void add_receiver_if_method(Sema *s, ASTNode *value, Type *owner,
                                   Type *declared) {
    if (!value || (value->kind != AST_FUNC_LITERAL && value->kind != AST_EXTERN_DEF)) return;
    if (value->sema.is_method || !owner_is_declared(s, owner)) return;
    if (declared) return;   /* a typed function field is an ordinary callback */
    ASTNode *self = ast_node_new(s->arena, AST_PARAM, value->token);
    ASTNode *type = ast_node_new(s->arena, AST_PATH, value->token);
    type->as.path.parts = arena_array_new(s->arena, sizeof(PathSegment));
    PathSegment seg = { (char *)owner_decl_name(owner), false, NULL, value->token };
    array_push(type->as.path.parts, &seg);
    memset(&self->token, 0, sizeof self->token);
    self->as.param.type = type;
    self->as.param.name = "self";
    Array *params = value->kind == AST_FUNC_LITERAL ? value->as.func.params : value->as.extern_def.params;
    array_insert(params, 0, &self);
    value->sema.is_method = true;
}

/* Define a global symbol. Its byte offset is assigned later, once every type
   is final (see `assign_global_slots`). */
static void check_redeclaration(Sema *s, Scope *scope, const char *name,
                                Type *type, Token at) {
    for (Symbol *old = scope_lookup_local(scope, name); old; old = old->next) {
        Type *prior = old->type;
        if (prior && type && prior->kind == TYPE_FUNC && type->kind == TYPE_FUNC) {
            if (prior->param_count != type->param_count) continue;
            bool same = true;
            for (size_t i = 0; i < type->param_count; i++)
                if (prior->params[i] != type->params[i]) same = false;
            if (!same) continue;
        }
        sema_error(s, at, "'%s' is already declared in this scope", name);
        return;
    }
}

static Symbol *define_member(Sema *s, Scope *scope, const char *name, Type *type,
                              SymbolKind kind, bool is_static, Token at) {
    if (name && *name && strchr("[]+-*/%<>=!&|^~", *name) &&
        type && type->kind == TYPE_FUNC) {
        for (size_t i = 0; i < type->param_count; i++) {

        }
    }
    check_redeclaration(s, scope, name, type, at);
    return scope_define(s->arena, scope, name, type, kind, is_static);
}

static Symbol *define_global(Sema *s, const char *name, Type *type, SymbolKind kind,
                             Token tok) {
    check_redeclaration(s, s->global, name, type, tok);
    Symbol *sym = scope_define(s->arena, s->global, name, type, kind, false);
    if (sym) {
        sym->is_global = true;
        sym->decl_tok = tok;
    }
    return sym;
}

/* Mark a member symbol: statics live in global storage. Instance members of an
   object get a byte offset later, in `assign_field_offsets`; the built-in
   primitives (String, Array) address their intrinsic fields by index. */
static void assign_member_slot(Sema *s, Type *owner, Symbol *sym, bool is_static) {
    (void)s;
    /* A method template has no storage: its instantiations do. */
    if (!sym || sym->is_generic) return;
    if (is_static) {
        sym->is_global = true;
    } else if (owner && owner->kind != TYPE_OBJ) {
        sym->slot = (int)owner->field_count++;
    }
}

/* A function member's signature. A member's own type parameters (a generic
   method) are bound as unknown types here: they are placeholders, since the
   real signature is built per method instantiation (`instantiate_func`). */
static Type *member_func_type(Sema *s, ASTNode *value, Scope *scope) {
    Array *own = value->as.func.type_params;
    Scope *fnscope = scope;
    if (own && array_length(own) > 0) {
        fnscope = scope_new(s->arena, scope);
        bind_type_parameters(s, fnscope, own, NULL, value->has_type_pack);
    } else {
        expand_function_parameters(s, value, fnscope);
    }
    return func_type_from_params(s, value->as.func.params, value->as.func.ret_type, fnscope, true);
}

/* True when a receiver can be written for `owner`: a named nominal type (an
   instance counts through its template). A `{}` literal's type has no name. */
static bool owner_has_name(Sema *s, Type *owner) {
    if (!owner) return false;
    Type *decl = owner->origin ? owner->origin : owner;
    /* A member type's symbol is in its owner's members scope, not in global. */
    if (decl->decl_sym && decl->decl_sym->kind == SYM_TYPE &&
        decl->decl_sym->type == decl)
        return true;
    if (!decl->name) return false;
    Symbol *sym = scope_lookup_local(s->global, decl->name);
    return sym && sym->kind == SYM_TYPE && sym->type == decl;
}

/* True when a member's value is a generic function: a template, checked per
   call, with no field or global of its own (`instantiate_func`). */
static bool member_is_template(ASTNode *value) {
    return value && value->kind == AST_FUNC_LITERAL && value->as.func.type_params &&
           array_length(value->as.func.type_params) > 0;
}

/* `::==` and `::<` are the comparison members: two parameters of the owner type
   and an `int` result (0/1), like the built-in comparisons. The other four
   comparisons are derived from these two. */
static void check_comparison_member(Sema *s, Type *owner, const char *member,
                                    Type *mt, Token at) {
    if (strcmp(member, "==") != 0 && strcmp(member, "<") != 0) return;
    if (!owner || owner->kind != TYPE_OBJ) {
        sema_error(s, at, "'::%s' can only be defined inside a type body", member);
        return;
    }
    if (!mt || mt->kind != TYPE_FUNC) {
        sema_error(s, at, "'::%s' must be a function", member);
        return;
    }
    if (mt->param_count != 2 || mt->params[0] != owner || mt->params[1] != owner) {
        sema_error(s, at, "'::%s' takes two '%s' parameters", member,
                   owner->name ? owner->name : "?");
        return;
    }
    if (mt->ret != lookup_builtin(s, "int") && mt->ret != s->types.bool_type)
        sema_error(s, at, "'::%s' must return 'int' or 'bool'", member);
}

/* A comparison that follows from `::==` and `::<` rather than being defined. */
static bool is_derived_comparison(const char *member) {
    return member && (strcmp(member, "!=") == 0 || strcmp(member, ">") == 0 ||
                      strcmp(member, "<=") == 0 || strcmp(member, ">=") == 0);
}

static void collect_member_assign_inner(Sema *s, ASTNode *node, Type *owner, Scope *scope) {
    if (!node->as.member_assign.is_declaration) {
        sema_error(s, node->token, "use ':=' to declare a member");
        return;
    }
    const char *member = node->as.member_assign.member;
    bool is_static = node->as.member_assign.is_static;
    ASTNode *value = node->as.member_assign.value;

    Type *mt = s->types.unknown;
    SymbolKind kind = SYM_MEMBER;
    int native_id = -1;
    bool is_func = false;
    if (value && value->kind == AST_FUNC_LITERAL) {
        if (!is_static) add_receiver_if_method(s, value, owner, NULL);
        mt = member_func_type(s, value, scope);
        value->type = mt;
        is_func = true;
        if (member_is_template(value) && !owner_has_name(s, owner))
            sema_error(s, value->token,
                       "a generic function member needs a named type to take a receiver");
    } else if (value && value->kind == AST_EXTERN_DEF) {
        if (!is_static) add_receiver_if_method(s, value, owner, NULL);
        mt = func_type_from_params(s, value->as.extern_def.params, value->as.extern_def.ret_type, scope, true);
        if (value->as.extern_def.c_variadic) sema_error(s, value->token, "C variadic declarations require extern C");
        value->type = mt;
        kind = SYM_FUNC;
        is_func = true;
        native_id = declaration_find(s, value->as.extern_def.name);
        if (native_id < 0)
            sema_error(s, value->token, "unknown native '%s'", value->as.extern_def.name);
        check_native_signature(s, mt, value->token, native_id,
                               owner == s->types.object && is_static && strcmp(member, "free") == 0);
        value->sema.native_id = native_id;
    }
    if (node->as.member_assign.declared_type) {
        mt = resolve_type_node(s, node->as.member_assign.declared_type, scope);
        if (!owner_is_declared(s, owner))
            sema_error(s, node->token, "typed statics require a named type or struct");
    }
    node->type = mt;
    /* `!=`, `>`, `<=` and `>=` are derived from `::==` and `::<`: defining one
       is a mistake wherever it is written — `T::!=` and `::!=` report alike
       (the parser accepts them as member names; Decision 2). */
    if (is_static && is_derived_comparison(member)) {
        Token at = node->as.member_assign.member_tok;
        if (!at.length) at = node->token;
        sema_error(s, at,
                   "define '::==' and '::<'; the other comparisons follow from them");
        return;
    }
    if (is_static) check_comparison_member(s, owner, member, mt, node->token);
    /* A member whose owner's type is not known yet cannot be collected: the
       check phase resolves it once the type is final. (Defining it here would
       pollute the shared unknown type.) */
    if (!owner || owner->kind == TYPE_UNKNOWN) return;
    if (incomplete_value(owner)) { require_value_layout(s, owner, node->token); return; }
    require_value_layout(s, mt, node->token);

    /* A plain value member is reused on re-assignment, so `obj.m = v` twice
       addresses one field. Function members overload, so each is its own
       symbol. */
    Symbol *existing = scope_lookup_local(owner->members, member);
    Symbol *inherited_method = NULL;
    if (is_func && !is_static && owner->super_type) {
        for (size_t i = 0; i < array_length(owner->members->symbols); i++) {
            Symbol *m = *(Symbol **)array_get(owner->members->symbols, i);
            if (!m->inherited_from || !m->is_method || strcmp(m->name, member) || m->type->param_count != mt->param_count) continue;
            bool same = true;
            for (size_t p = 1; p < mt->param_count; p++) if (mt->params[p] != m->type->params[p]) same = false;
            if (!same) continue;
            inherited_method = m->inherited_from;
            if (!node->is_override) sema_error(s, node->token, "inherited method '%s' requires 'override'", member);
            if (mt->ret != m->type->ret) sema_error(s, node->token, "override return type must match the base method");
            for (size_t p = 1; p < mt->param_count; p++)
                if (type_param_moves(mt, p) != type_param_moves(m->type, p))
                    sema_error(s, node->token, "override move modes must match the base method");
            array_remove(owner->members->symbols, i, NULL);
            existing = NULL;
            break;
        }
    }
    if (existing && existing->is_private != node->is_private &&
        (!is_func || !existing->type || existing->type->kind != TYPE_FUNC))
        sema_error(s, node->token, "cannot change visibility of member '%s'", member);
    Symbol *sym = is_func ? NULL : existing;
    if (!sym) {
        sym = define_member(s, owner->members, member, mt, kind, is_static, node->as.member_assign.member_tok);
        if (sym) assign_member_slot(s, owner, sym, is_static);
    }
    if (sym) sym->decl_tok = node->token;
    if (!existing || sym != existing) member_visibility(s, sym, node, owner);
    if (sym) {
        sym->native_id = native_id;
        if (native_id >= 0) sym->decl_file = s->diag->file;
        sym->decl = node;
        if (is_func) {
            sym->kind = kind;
            sym->is_method = !is_static;
            sym->init = value;
            if (!is_static && node->as.member_assign.target) {
                sym->is_global = !(owner->kind == TYPE_OBJ && (owner->definition || owner->origin));
                sym->slot = -1;
            }
        }
        if (sym->type == s->types.unknown && mt != s->types.unknown) sym->type = mt;
        if (is_func && member_is_template(value)) {
            /* A generic method: a template checked per call, with nothing of its
               own (its instantiations own the globals). */
            sym->is_generic = true;
            sym->decl = value;
            sym->decl_file = s->diag->file;
        }
    }
    if (sym && sym->is_method) {
        sym->inherited_from = inherited_method;
        sym->method_family = inherited_method ? inherited_method->method_family : sym;
        sym->overrides = node->is_override;
    }
    node->sym = sym;
}

static void collect_member_assign(Sema *s, ASTNode *node, Type *owner, Scope *scope) {
    /* A repeated value declaration still writes existing storage. Check it
       in the caller's context before granting a newly declared method access. */
    if (node->as.member_assign.target && owner && owner->members) {
        Symbol *existing = scope_lookup_local(owner->members, node->as.member_assign.member);
        ASTNode *value = node->as.member_assign.value;
        bool overload = existing && existing->type && existing->type->kind == TYPE_FUNC &&
                        value && (value->kind == AST_FUNC_LITERAL || value->kind == AST_EXTERN_DEF);
        if (!overload) check_access(s, existing, node->token);
    }
    Type *saved_access = s->access_owner;
    s->access_owner = owner;
    collect_member_assign_inner(s, node, owner, scope);
    s->access_owner = saved_access;
}

/* The member name of a table field — `name = value`, `Type name = value`, or
   `::name = value` — or NULL when the field is none of those. */
static const char *table_field_name(ASTNode *field) {
    if (!field) return NULL;
    if (field->kind == AST_ASSIGN) return simple_path_name(field->as.assign.target);
    if (field->kind == AST_BIND) return field->as.bind.name;
    /* `::name = value` declares a static; a non-static `member.member = value`
       is an initializer statement, which declares nothing. */
    if (field->kind == AST_MEMBER_ASSIGN && field->as.member_assign.is_static)
        return field->as.member_assign.member;
    return NULL;
}

/* The value expression of a table field, matching `table_field_name`. */
static ASTNode *table_field_value(ASTNode *field) {
    if (!field) return NULL;
    if (field->kind == AST_ASSIGN) return field->as.assign.value;
    if (field->kind == AST_BIND) return field->as.bind.value;
    if (field->kind == AST_MEMBER_ASSIGN) return field->as.member_assign.value;
    return NULL;
}

static void collect_enum_members(Sema *s, ASTNode *stmt, Scope *scope) {
    Type *et = stmt->type;
    if (!et || et->kind != TYPE_ENUM || et->base != s->types.unknown) return;
    Symbol *int_sym = scope_lookup(s->global, "int");
    Type *int_type = (int_sym && int_sym->kind == SYM_TYPE) ? int_sym->type : s->types.unknown;

    long long next = 0;
    Type *underlying = NULL;
    Array *items = stmt->as.enum_def.items;
    for (size_t i = 0; i < array_length(items); i++) {
        EnumItem *item = (EnumItem *)array_get(items, i);
        Type *vt;
        bool is_const = false;
        long long value = 0;
        if (item->value) {
            vt = check_expr(s, item->value, scope);
            /* A literal item takes the type the earlier items
               established (`A = uint(1)`, `B = 2`). */
            if (underlying) {
                Type *at = adapt_literal_to(s, item->value, underlying);
                if (at) vt = at;
            }
            long long v;
            if (int_const_value(item->value, &v)) { next = v + 1; value = v; is_const = true; }
        } else {
            item->auto_value = (long)next;
            value = next;
            next++;
            vt = int_type;
            is_const = true;
        }
        if (!underlying) underlying = vt;
        else if (underlying != vt) {
            sema_error(s, stmt->token, "enum values must all have the same type");
        }
        Symbol *isym = scope_define(s->arena, et->members, item->name, et, SYM_MEMBER, true);
        if (isym) {
            isym->is_enum_item = true;
            if (is_const) {
                isym->has_const = true;
                isym->const_value = value;
            } else {
                /* A non-constant item (a constructor call, a
                   string, ...) is a static like any other: it
                   has storage and an emitted initializer. */
                isym->is_global = true;
                isym->init = item->value;
            }
        }
    }
    et->base = underlying ? underlying : int_type;
    et->size = et->base ? et->base->size : 0;
}

static void collect_table_members(Sema *s, ASTNode *table, Type *owner, Scope *scope) {
    Type *saved_access = s->access_owner;
    if (owner_is_declared(s, owner)) s->access_owner = owner;
    collect_table_enums(s, table, owner);
    /* Make member type names visible in signatures as well as defaults. */
    Scope *type_scope = NULL;
    if (owner && owner->members) {
        for (size_t i = 0; i < array_length(owner->members->symbols); i++) {
            Symbol *sym = *(Symbol **)array_get(owner->members->symbols, i);
            if (sym && sym->kind == SYM_TYPE) {
                if (!type_scope) type_scope = scope_new(s->arena, scope);
                array_push(type_scope->symbols, &sym);
            }
        }
    }
    if (type_scope) scope = type_scope;
    Array *fields = table->as.table.fields;
    /* Enum values must exist before member signatures and defaults use them. */
    for (size_t i = 0; i < array_length(fields); i++) {
        ASTNode *field = *(ASTNode **)array_get(fields, i);
        if (field && field->kind == AST_ENUM_DEF)
            collect_enum_members(s, field, scope);
    }
    for (size_t i = 0; i < array_length(fields); i++) {
        ASTNode *field = *(ASTNode **)array_get(fields, i);
        if (!field) continue;

        if (field->kind == AST_ENUM_DEF) continue;

        const char *inherited_name = table_field_name(field);
        Symbol *inherited = inherited_name && owner && owner->super_type
            ? scope_lookup_local(owner->members, inherited_name) : NULL;
        if (inherited && !inherited->inherited_from) inherited = NULL;
        ASTNode *field_value = table_field_value(field);
        bool method_decl = field_value && field_value->kind == AST_FUNC_LITERAL &&
            field->kind == AST_ASSIGN;
        if (inherited && !method_decl) {
            check_access(s, inherited, field->token);
            if (inherited->is_method || field->kind != AST_ASSIGN || field->as.assign.is_declaration || field->is_override) {
                sema_error(s, field->token, "cannot redeclare inherited member '%s'; assign its default with '='", inherited_name);
            } else {
                inherited->init = field_value;
                field->sym = inherited;
                field->type = inherited->type;
                field->as.assign.target->sym = inherited;
            }
            continue;
        }
        if (method_decl) {
            add_receiver_if_method(s, field_value, owner, NULL);
            Type *signature = member_func_type(s, field_value, scope);
            Symbol *match = NULL;
            for (size_t j = 0; j < array_length(owner->members->symbols); j++) {
                Symbol *candidate = *(Symbol **)array_get(owner->members->symbols, j);
                if (!candidate->inherited_from || strcmp(candidate->name, inherited_name) != 0) continue;
                if (!candidate->is_method) {
                    sema_error(s, field->token, "method conflicts with inherited field '%s'", inherited_name);
                    continue;
                }
                Type *bt = candidate->type;
                bool same = bt && signature && bt->param_count == signature->param_count;
                for (size_t k = 1; same && k < bt->param_count; k++)
                    if (bt->params[k] != signature->params[k]) same = false;
                if (same) { match = candidate; break; }
            }
            inherited = match;
            if (match) {
                check_access(s, match, field->token);
                if (!field->is_override) sema_error(s, field->token, "inherited method '%s' requires 'override'", inherited_name);
                if (match->type->ret != signature->ret)
                    sema_error(s, field->token, "override return type must match the base method");
                for (size_t k = 1; k < signature->param_count; k++)
                    if (type_param_moves(match->type, k) != type_param_moves(signature, k))
                        sema_error(s, field->token, "override move modes must match the base method");
                if (match->is_generic != member_is_template(field_value) ||
                    (match->is_generic && array_length(match->decl->as.func.type_params) != array_length(field_value->as.func.type_params)))
                    sema_error(s, field->token, "override generic parameters must match the base method");
                /* Remove this inherited overload before defining its replacement. */
                for (size_t j = 0; j < array_length(owner->members->symbols); j++)
                    if (*(Symbol **)array_get(owner->members->symbols, j) == match) {
                        array_remove(owner->members->symbols, j, NULL); break;
                    }
            }
        } else if (field->is_override) {
            sema_error(s, field->token, "override requires an instance method");
        }

        if (field->kind == AST_BIND) {
            /* `Type name = value` declares a member with an explicit type. */
            const char *name = field->as.bind.name;
            if (!name || !owner || !owner->members) continue;
            Type *declared = resolve_type_node(s, field->as.bind.type, scope);
            require_value_layout(s, declared, field->token);
            field->type = declared;
            add_receiver_if_method(s, field->as.bind.value, owner, declared);
            Symbol *sym = define_member(s, owner->members, name, declared, SYM_MEMBER, false, field->token);
            assign_member_slot(s, owner, sym, false);
            field->sym = sym;
            if (sym) {
                sym->init = field->as.bind.value;
                sym->is_method = field->as.bind.value && field->as.bind.value->sema.is_method;
                sym->decl_tok = field->token;
                sym->decl = field;
            }
        } else if (field->kind == AST_ASSIGN) {
            if (!field->as.assign.is_declaration && owner_is_declared(s, owner))
                sema_error(s, field->token, "use ':=' to declare an inferred member");
            const char *name = simple_path_name(field->as.assign.target);
            ASTNode *value = field->as.assign.value;
            if (!name) continue;
            if (value && value->kind == AST_TABLE_LITERAL) {
                /* A nested `{}` is an object with its own structural type. */
                Type *t = type_obj(&s->types, name);
                t->generic_object = true;
                value->type = t;
                field->type = t;
                collect_table_members(s, value, t, scope);
                Symbol *sym = define_member(s, owner->members, name, t, SYM_MEMBER, false, field->token);
                assign_member_slot(s, owner, sym, false);
                field->sym = sym;
                if (sym) sym->decl_tok = field->token;
            } else if (value && value->kind == AST_FUNC_LITERAL) {
                add_receiver_if_method(s, value, owner, NULL);
                Type *mt = member_func_type(s, value, scope);
                value->type = mt;
                field->type = mt;
                Symbol *sym = define_member(s, owner->members, name, mt, SYM_MEMBER, false, field->token);
                if (sym) sym->decl_tok = field->token;
                if (sym && member_is_template(value)) {
                    if (!owner_has_name(s, owner))
                        sema_error(s, value->token,
                                   "a generic function member needs a named type to take a receiver");
                    sym->is_generic = true;
                    sym->decl = value;
                    sym->decl_file = s->diag->file;
                } else {
                    if (sym) { sym->decl = field; sym->is_method = value && value->sema.is_method; }
                    assign_member_slot(s, owner, sym, false);
                }
                field->sym = sym;
            } else {
                Symbol *sym = define_member(s, owner->members, name, s->types.unknown, SYM_MEMBER, false, field->token);
                assign_member_slot(s, owner, sym, false);
                field->sym = sym;
                if (sym) sym->decl_tok = field->token;
            }
            /* The declared value is also the member's default, applied when a
               `{}` literal omits it. A method template has none. */
            if (field->sym && !field->sym->is_generic) field->sym->init = value;
            if (field->sym && value && value->sema.is_method) field->sym->is_method = true;
            if (field->sym && field->as.assign.target)
                field->as.assign.target->sym = field->sym;
        } else if (field->kind == AST_MEMBER_ASSIGN) {
            /* `::name = value` declares a static. A non-static
               `member.member = value` is an *initializer statement*: it runs
               after the object is built, so it declares nothing — the check
               phase resolves its target and member like any other write. A
               declared type keeps them, because a `{}` literal of that type
               is what emits them (the type body is never generated as an
               object); a `{}` literal's own are its fields. */
            if (field->as.member_assign.is_static) {
                collect_member_assign(s, field, owner, scope);
            } else if (owner && owner_is_declared(s, owner)) {
                if (!owner->initializers)
                    owner->initializers = arena_array_new(s->arena, sizeof(ASTNode *));
                array_push(owner->initializers, &field);
            }
        } else {
            /* Anything else would be silently dropped from the type, which is
               how `String s` (no initializer) used to disappear. That input
               parses as two bare paths — the type, then the name — so skip the
               type half and report the name once. */
            const char *bare = simple_path_name(field);
            if (bare && lookup_type_name(scope, bare)) continue;
            sema_error(s, field->token,
                       "expected 'name = value' or 'Type name = value' in a table member");
        }
        if (field->sym && field->kind != AST_MEMBER_ASSIGN)
            member_visibility(s, field->sym, field, owner);
        if (field->sym && field->sym->is_method) {
            field->sym->inherited_from = inherited ? inherited->inherited_from : NULL;
            field->sym->overrides = field->is_override;
            field->sym->method_family = inherited ? inherited->method_family : field->sym;
            if (field->sym->is_generic) field->sym->init = field_value;
        }
    }
    s->access_owner = saved_access;
}

/* C declarations describe the actual ABI: no implicit object/String conversions. */
static bool source_c_type(Sema *s, Type *type, bool result, unsigned depth) {
    if (!type || depth > 48) return false;
    if (type_is_storage_reference(type)) return incomplete_value(type->referent) || source_c_type(s, type->referent, true, depth + 1);
    if (type->referent) return false;
    if (type->kind == TYPE_ENUM) {
        resolve_enum_layout(s, type);
        Type *base = type->base;
        return base && base->kind == TYPE_PACKED && !base->count && !base->is_bool && !base->is_float && source_c_type(s, base, false, depth + 1);
    }
    if (type->kind == TYPE_CVALIST) return !result;
    if (type->kind == TYPE_CFUNC) return source_c_signature(s, type->base, depth + 1);
    if (type->kind == TYPE_VOID) return result;
    if (type->kind != TYPE_PACKED) return false;
    if (!type->count)
        return type == s->types.bool_type || type == s->types.byte || type == s->types.int_type || type == s->types.uint_type || type == s->types.uint16_type || type == s->types.int8_type ||
            type == s->types.int64_type || type == s->types.uint64_type ||
            type == s->types.float_type || type == s->types.double_type;
    for (size_t i = 0; i < type->count; i++)
        if (!source_c_type(s, type_packed_element(type, i), false, depth + 1)) return false;
    return true;
}

static int register_source_native(Sema *s, ASTNode *node, Type *ft) {
    const char *library = node->as.extern_def.library;
    if (!library) return declaration_find(s, node->as.extern_def.name);
    if (library[0] == '/' || strchr(library, '\\') || strchr(library, ':')) {
        sema_error(s, node->token, "C library path must be relative to the binding file");
        return -1;
    }
    /* Package paths stay relative and portable when copied beside an artifact. */
    const char *component = library;
    for (const char *p = library;; p++) if (*p == '/' || !*p) {
        size_t n = (size_t)(p - component);
        if (!n || (n == 1 && component[0] == '.') ||
            (n == 2 && component[0] == '.' && component[1] == '.')) {
            sema_error(s, node->token, "C library path must not contain empty, '.' or '..' components");
            return -1;
        }
        if (!*p) break;
        component = p + 1;
    }
    bool valid = source_c_type(s, ft->ret, true, 0);
    for (size_t i = 0; i < ft->param_count; i++)
        valid = source_c_type(s, ft->params[i], false, 0) && !type_param_moves(ft, i) && valid;
    if (!valid) {
        sema_error(s, node->token, "C declarations require C-compatible scalar, struct or ref types; convert Strings explicitly with to_cstr()");
        return -1;
    }
    uint64_t hash = UINT64_C(0xcbf29ce484222325);
    const char *texts[] = {s->diag->file, library};
    for (size_t i = 0; i < 2; i++) {
        const unsigned char *p = (const unsigned char *)texts[i];
        do { hash ^= *p; hash *= UINT64_C(0x100000001b3); } while (*p++);
    }
    char id[32], name[512], signature[256];
    snprintf(id, sizeof id, "c_%016llx", (unsigned long long)hash);
    if (s->extern_namespace) {
        uint64_t scope_hash = UINT64_C(0xcbf29ce484222325);
        const unsigned char *p = (const unsigned char *)s->extern_namespace->name;
        do { scope_hash ^= *p; scope_hash *= UINT64_C(0x100000001b3); } while (*p++);
        snprintf(name, sizeof name, "%s_%016llx_%s", id,
                 (unsigned long long)scope_hash, node->as.extern_def.name);
    } else snprintf(name, sizeof name, "%s_%s", id, node->as.extern_def.name);
    type_str(ft, signature, sizeof signature);
    if (strlen(name) == sizeof name - 1 || strlen(signature) == sizeof signature - 1) {
        sema_error(s, node->token, "C declaration name or signature is too long"); return -1;
    }
    if (declaration_find(s, name) >= 0) {
        sema_error(s, node->token, "duplicate C symbol '%s' in this library", node->as.extern_def.name);
        return -1;
    }
    NativeDecl *items = arena_alloc(s->arena, (s->natives.count + 1) * sizeof *items);
    memcpy(items, s->natives.items, s->natives.count * sizeof *items);
    size_t index = s->natives.count;
    items[index] = (NativeDecl){arena_strndup(s->arena, name, strlen(name)),
        arena_strndup(s->arena, signature, strlen(signature)), true, false,
        type_native_abi_hash(s->arena, ft)};
    s->natives = (NativeCatalog){items, index + 1};
    if (!s->source_natives) s->source_natives = arena_array_new(s->arena, sizeof(SourceNative));
    SourceNative native = {node, s->diag->file, library, arena_strndup(s->arena, id, strlen(id))};
    array_push(s->source_natives, &native);
    return (int)index;
}

static void collect_defs(Sema *s, ASTNode *program) {
    Array *stmts = program->as.program.stmts;
    for (size_t i = 0; i < array_length(stmts); i++) {
        ASTNode *stmt = *(ASTNode **)array_get(stmts, i);
        if (stmt->is_private && (stmt->kind == AST_BIND || stmt->kind == AST_ASSIGN))
            sema_error(s, stmt->token, "private declarations require a named type or struct owner");
        if (stmt->is_override && stmt->kind != AST_MEMBER_ASSIGN)
            sema_error(s, stmt->token, "override requires an instance method of a derived type");
    }

    /* A file-scope declared binding declares a variable. Register it before
       anything else, so a later `name = ...` writes that variable instead of
       becoming a second symbol of the same name (which would look like an
       ambiguous overload). */
    for (size_t i = 0; i < array_length(stmts); i++) {
        ASTNode *stmt = *(ASTNode **)array_get(stmts, i);
        if (!stmt || stmt->kind != AST_BIND) continue;
        const char *name = stmt->as.bind.name;
        if (!name || !stmt->as.bind.type) continue;   /* inferred: done while checking */
        if (scope_lookup(s->global, name)) continue;  /* already declared, or a type */
        Type *declared = resolve_type_node(s, stmt->as.bind.type, s->global);
        require_value_layout(s, declared, stmt->token);
        Symbol *sym = define_global(s, name, declared, SYM_VALUE, stmt->token);
        if (sym) sym->decl = stmt;
        stmt->sym = sym;
        stmt->type = declared;
    }
    for (size_t i = 0; i < array_length(stmts); i++) {
        ASTNode *stmt = *(ASTNode **)array_get(stmts, i);
        if (!stmt) continue;

        switch (stmt->kind) {
            case AST_PACKED_DEF: {
                ASTNode *body = stmt->as.packed_def.body;
                if (body && stmt->type) {
                    Array *fields = body->as.table.fields;
                    for (size_t j = 0; j < array_length(fields); j++) {
                        ASTNode *field = *(ASTNode **)array_get(fields, j);
                        if (field->kind == AST_MEMBER_ASSIGN && field->as.member_assign.is_static)
                            collect_member_assign(s, field, stmt->type, s->global);
                    }
                }
                break;
            }
            case AST_TYPE_DEF: {
                Type *t = stmt->type;
                /* A generic template's body is checked per instantiation. */
                if (t && !t->is_template) {
                    stmt->as.type_def.body->type = t;
                    /* A member type's own name is not in scope for its body
                       (`Terminal::Widget`); surface it while the members
                       are collected, for `(Widget x)` in a signature
                       (`plans/qualified_type_declarations.md`). */
                    Type *saved_owner = s->cur_owner;
                    s->cur_owner = t;
                    collect_type_members(s, t);
                    s->cur_owner = saved_owner;
                }
                break;
            }

            case AST_ENUM_DEF:
                collect_enum_members(s, stmt, s->global);
                break;

            case AST_ASSIGN: {
                if (!stmt->as.assign.is_declaration) break;
                const char *name = simple_path_name(stmt->as.assign.target);
                ASTNode *value = stmt->as.assign.value;
                if (!name) break;
                Symbol *existing = scope_lookup(s->global, name);
                if (existing && existing->kind == SYM_TYPE) {
                    /* Assigning to a type name is an error; leave the symbol
                       alone and let the check phase report it. */
                    break;
                }
                if (existing && existing->kind == SYM_VALUE) {
                    sema_error(s, stmt->token, "'%s' is already declared in this scope", name);
                    /* The name is a declared variable (`Type name = value`),
                       so this statement writes it rather than defining a
                       function overload of the same name. */
                    stmt->sym = existing;
                    stmt->type = existing->type;
                    break;
                }
                if (value && value->kind == AST_FUNC_LITERAL && value->as.func.type_params) {
                    /* A generic function: a template with no storage of its own.
                       Each call instantiates it for its argument types. */
                    if (scope_lookup_local(s->global, name))
                        sema_error(s, stmt->token,
                                   "cannot overload a generic function '%s'", name);
                    /* The names were validated with the types
                       (`collect_types`); here they only bind the placeholder
                       signature. */
                    Scope *tparams = scope_new(s->arena, s->global);
                    Array *tnames = value->as.func.type_params;
                    bind_type_parameters(s, tparams, tnames, NULL, value->has_type_pack);
                    Type *ft = func_type_from_params(s, value->as.func.params,
                                                     value->as.func.ret_type, tparams, true);
                    value->type = ft;
                    stmt->type = ft;
                    Symbol *sym = define_global(s, name, ft, SYM_FUNC, stmt->token);
                    if (sym) {
                        sym->is_global = false;   /* a template holds no value */
                        sym->is_generic = true;
                        sym->decl = value;
                        sym->decl_file = s->diag->file;
                    }
                    stmt->sym = sym;
                } else if (value && value->kind == AST_FUNC_LITERAL) {
                    /* A concrete function cannot join a generic one of the same
                       name: overset resolution has no template to compare. */
                    Symbol *existing_fn = scope_lookup_local(s->global, name);
                    if (existing_fn && existing_fn->is_generic)
                        sema_error(s, stmt->token,
                                   "cannot overload a generic function '%s'", name);
                    Type *ft = func_type_from_params(s, value->as.func.params, value->as.func.ret_type, s->global, true);
                    value->type = ft;
                    stmt->type = ft;
                    Symbol *fsym = define_global(s, name, ft, SYM_FUNC, stmt->token);
                    if (fsym) {
                        fsym->decl = stmt;
                        fsym->decl_file = s->diag->file;
                    }
                    stmt->sym = fsym;
                } else if (value && value->kind == AST_EXTERN_DEF) {
                    Type *ft = func_type_from_params(s, value->as.extern_def.params,
                                                     value->as.extern_def.ret_type, s->global, true);
                    if (value->as.extern_def.c_variadic) sema_error(s, value->token, "C variadic declarations require extern C");
                    value->type = ft;
                    stmt->type = ft;
                    int id = declaration_find(s, value->as.extern_def.name);
                    if (id < 0)
                        sema_error(s, value->token, "unknown native '%s'", value->as.extern_def.name);
                    check_native_signature(s, ft, value->token, id, false);
                    value->sema.native_id = id;
                    Symbol *sym = define_global(s, name, ft, SYM_FUNC, stmt->token);
                    if (sym) {
                        sym->native_id = id;
                        sym->decl = stmt;
                        sym->decl_file = s->diag->file;
                    }
                    stmt->sym = sym;
                } else if (value && value->kind == AST_TABLE_LITERAL) {
                    /* A `{}` literal is an object with its own structural type. */
                    Type *t = type_obj(&s->types, name);
                    t->generic_object = true;
                    value->type = t;
                    stmt->type = t;
                    collect_table_members(s, value, t, s->global);
                    stmt->sym = define_global(s, name, t, SYM_VALUE, stmt->token);
                } else {
                    stmt->sym = define_global(s, name, s->types.unknown, SYM_VALUE,
                                              stmt->token);
                }
                break;
            }

            case AST_MEMBER_ASSIGN: {
                if (!stmt->as.member_assign.is_declaration) break;
                ASTNode *target = stmt->as.member_assign.target;
                Type *owner = NULL;
                /* Only collect members when the owner's type is already known.
                   A value whose type is inferred in the check phase is handled
                   there (resolving it here would fail on the unknown type). */
                if (target && target->kind == AST_PATH &&
                    array_length(target->as.path.parts) > 0) {
                    PathSegment *first = (PathSegment *)array_get(target->as.path.parts, 0);
                    Symbol *fs = scope_lookup(s->global, first->name);
                    if (fs && fs->type && fs->type->kind != TYPE_UNKNOWN)
                        owner = resolve_path(s, target, s->global);
                }
                collect_member_assign(s, stmt, owner, s->global);
                break;
            }

            case AST_EXTERN_BLOCK: {
                Scope *saved = s->global;
                Type *saved_namespace = s->extern_namespace;
                if (stmt->as.extern_block.name) {
                    if (!stmt->type) break;
                    s->global = stmt->type->members;
                    s->extern_namespace = stmt->type;
                }
                ASTNode unit = {0};
                unit.kind = AST_PROGRAM;
                unit.as.program.stmts = stmt->as.extern_block.declarations;
                collect_defs(s, &unit);
                if (stmt->as.extern_block.name) for (size_t j = 0; j < array_length(unit.as.program.stmts); j++) {
                    ASTNode *decl = *(ASTNode **)array_get(unit.as.program.stmts, j);
                    if (decl && decl->kind == AST_EXTERN_DEF && decl->sym) decl->sym->is_static = true;
                }
                s->global = saved;
                s->extern_namespace = saved_namespace;
                break;
            }
            case AST_EXTERN_DEF: {
                Type *ft = func_type_from_params(s, stmt->as.extern_def.params,
                                                 stmt->as.extern_def.ret_type, s->global, true);
                if (stmt->as.extern_def.c_variadic) {
                    if (!stmt->as.extern_def.library || !ft->param_count) sema_error(s, stmt->token, "C variadic declarations require extern C and at least one fixed parameter");
                    ft = type_c_variadic(&s->types, ft->params, ft->param_count, ft->ret, ft->param_count);
                }
                stmt->type = ft;
                int id = register_source_native(s, stmt, ft);
                if (id < 0)
                    sema_error(s, stmt->token, "unknown native '%s'", stmt->as.extern_def.name);
                check_native_signature(s, ft, stmt->token, id, false);
                stmt->sema.native_id = id;
                Symbol *sym = define_global(s, stmt->as.extern_def.name, ft, SYM_FUNC,
                                            stmt->token);
                if (sym) {
                    sym->native_id = id;
                    sym->decl = stmt;
                    sym->decl_file = s->diag->file;
                }
                stmt->sym = sym;
                break;
            }

            default:
                break;
        }
    }
}

/* ------------------------------------------------------------------ */
/* Phase B: check bodies                                              */
/* ------------------------------------------------------------------ */

static Type *check_expr(Sema *s, ASTNode *node, Scope *scope);
static Type *check_expr_as(Sema *s, ASTNode *node, Scope *scope, Type *expect);
static void check_stmt(Sema *s, ASTNode *node, Scope *scope);
static void check_block(Sema *s, ASTNode *block, Scope *scope);

static Type *lookup_builtin(Sema *s, const char *name) {
    Symbol *sym = scope_lookup(s->global, name);
    if (sym && sym->kind == SYM_TYPE) return sym->type;
    return s->types.unknown;
}

/* The type named `name` visible from `scope`, if any. A binding that reuses
   such a name would hide the type, so it is rejected. */
static Symbol *lookup_type_name(Scope *scope, const char *name) {
    for (Scope *sc = scope; sc; sc = sc->parent) {
        for (size_t i = array_length(sc->symbols); i > 0; i--) {
            Symbol *sym = *(Symbol **)array_get(sc->symbols, i - 1);
            if (sym && sym->kind == SYM_TYPE && sym->name && strcmp(sym->name, name) == 0)
                return sym;
        }
    }
    return NULL;
}

/* The unit that owns `file`, or NULL. */
static ProgramUnit *unit_for_file(Sema *s, const char *file) {
    if (!file) return NULL;
    for (size_t i = 0; i < array_length(s->programs); i++) {
        ProgramUnit *u = *(ProgramUnit **)array_get(s->programs, i);
        if (u && u->file && strcmp(u->file, file) == 0) return u;
    }
    return NULL;
}

/* The type named `name` that the unit being checked could itself see when its
   types were collected (its own declarations and its imports'). The prelude
   and the script share one global scope, so a script's type must not turn a
   prelude binding into an error the prelude could not mean; a binding that
   hides a type of its own unit (or an import) is still rejected. */
static Symbol *lookup_type_name_own_unit(Sema *s, Scope *scope, const char *name) {
    ProgramUnit *unit = unit_for_file(s, s->diag->file);
    size_t limit = unit ? unit->type_count : array_length(s->global->symbols);
    for (Scope *sc = scope; sc; sc = sc->parent) {
        bool global = (sc == s->global);
        for (size_t i = array_length(sc->symbols); i > 0; i--) {
            if (global && i > limit) continue;   /* a later unit's type */
            Symbol *sym = *(Symbol **)array_get(sc->symbols, i - 1);
            if (sym && sym->kind == SYM_TYPE && sym->name && strcmp(sym->name, name) == 0)
                return sym;
        }
    }
    return NULL;
}

/* Collect every symbol named `name` defined directly in `scope`. */
static void collect_scope_symbols(Scope *scope, const char *name, Array *out) {
    for (size_t i = 0; i < array_length(scope->symbols); i++) {
        Symbol *sym = *(Symbol **)array_get(scope->symbols, i);
        if (sym && sym->name && strcmp(sym->name, name) == 0) array_push(out, &sym);
    }
}

/* Resolve the type denoted by the first `count` segments of a path. */
/* Resolve the type denoted by the first `count` segments of a path. A segment
   carrying type arguments instantiates (`Box<int>::new`), and a template
   written without them is an error. */
static Type *resolve_prefix_type(Sema *s, Array *parts, size_t count, Scope *scope,
                                 Token at) {
    if (count == 0) return NULL;
    PathSegment *first = (PathSegment *)array_get(parts, 0);
    Symbol *sym = lookup_value_name(s, scope, first->name);
    if (!sym) return NULL;
    Type *cur = segment_type(s, sym, first, scope, at);
    for (size_t i = 1; i < count; i++) {
        PathSegment *seg = (PathSegment *)array_get(parts, i);
        if (!cur || !cur->members) return NULL;
        Symbol *m = scope_lookup_local(cur->members, seg->name);
        if (!m) return NULL;
        cur = segment_type(s, m, seg, scope, at);
    }
    return cur;
}

/* Walk a path from an already-resolved first symbol to its last segment. */
static Symbol *walk_path_from(Symbol *sym, Array *parts, size_t count) {
    for (size_t i = 1; i < count; i++) {
        PathSegment *seg = (PathSegment *)array_get(parts, i);
        if (!sym->type || !sym->type->members) return NULL;
        Symbol *m = scope_lookup_local(sym->type->members, seg->name);
        if (!m) return NULL;
        sym = m;
    }
    return sym;
}

/* Resolve a path to its final symbol (the last segment). */
static Symbol *resolve_path_symbol(Array *parts, size_t count, Scope *scope) {
    if (count == 0) return NULL;
    PathSegment *first = (PathSegment *)array_get(parts, 0);
    Symbol *sym = scope_lookup(scope, first->name);
    if (!sym) return NULL;
    return walk_path_from(sym, parts, count);
}

/* A user object type (as opposed to the open base `object`). */
static bool is_nominal_obj(Sema *s, Type *t) {
    return t && t->kind == TYPE_OBJ && t != s->types.object;
}

static bool table_literal_matches(Sema *s, ASTNode *node, Type *expect);

static bool reference_addressable(ASTNode *node) {
    if (!node) return false;
    if (node->kind == AST_UNARY_EXPR && node->as.unary.op.kind == TOKEN_STAR) return true;
    if (node->kind == AST_PATH) {
        Symbol *sym = node->sym;
        if (!sym || sym->kind == SYM_TYPE || sym->has_const || node->sema.bound_method) return false;
        size_t n = array_length(node->sema.syms);
        if (n > 1) {
            Type *parent = (*(Symbol **)array_get(node->sema.syms, n - 2))->type;
            if (parent->kind == TYPE_ARRAY || parent->kind == TYPE_STRING) return false;
        }
        return true;
    }
    if (node->kind == AST_MEMBER_ACCESS) {
        ASTNode *parent = node->as.member_access.object;
        if (parent->type->kind == TYPE_ARRAY || parent->type->kind == TYPE_STRING) return false;
        return type_is_tagged(parent->type) || parent->type->referent || reference_addressable(parent);
    }
    if (node->kind == AST_INDEX) {
        ASTNode *parent = node->as.index.target;
        return parent->type->kind == TYPE_ARRAY || parent->type->referent || reference_addressable(parent);
    }
    return false;
}

static void reference_wrap(Sema *s, ASTNode *node, bool address, Type *type) {
    if (!address && incomplete_value(type)) { require_value_layout(s, type, node->token); return; }
    ASTNode *operand = arena_alloc(s->arena, sizeof *operand);
    *operand = *node;
    Token token = node->token;
    memset(node, 0, sizeof *node);
    node->kind = AST_UNARY_EXPR;
    node->token = token;
    node->as.unary.op = token;
    node->as.unary.op.kind = address ? TOKEN_IDENTIFIER : TOKEN_STAR;
    node->as.unary.op.start = address ? "ref" : "*";
    node->as.unary.op.length = address ? 3 : 1;
    node->as.unary.operand = operand;
    node->type = type;
    if (address && operand->kind == AST_PATH && array_length(operand->sema.syms)) {
        Symbol *root = *(Symbol **)array_get(operand->sema.syms, 0);
        root->address_taken = true;
    }
}

static Type *reference_read(Sema *s, ASTNode *node, Type *type) {
    if (type_is_storage_reference(type) && type->referent->kind != TYPE_VOID &&
        !incomplete_value(type->referent) &&
        !type->referent->referent) {
        reference_wrap(s, node, false, type->referent);
        return type->referent;
    }
    return type;
}

/* True if an argument matches a parameter. An array literal can build a packed
   aggregate when the element type and count match; a `{}` literal can build a
   nominal object when every member it writes fits. */
static bool arg_matches(Sema *s, Type *param, ASTNode *arg, Type *argt) {
    if (param == argt) return true;
    if (type_is_storage_reference(param))
        return argt && (argt->kind == TYPE_NULL ||
            (argt == param->referent && reference_addressable(arg)));
    if (type_is_storage_reference(argt) && !argt->referent->referent)
        return assignable(s, param, argt->referent);
    if (arg && arg->kind == AST_CONDITIONAL_EXPR)
        return arg_matches(s, param, arg->as.conditional.then_expr, arg->as.conditional.then_expr->type) &&
               arg_matches(s, param, arg->as.conditional.else_expr, arg->as.conditional.else_expr->type);
    /* An integer literal fits a parameter by value (`f(2)` for `f(uint)`). */
    if (arg) {
        bool neg;
        unsigned long long mag;
        if (literal_int_value(arg, &neg, &mag) && literal_fits(param, neg, mag))
            return true;
    }
    if (is_packed_agg(param) && arg && arg->kind == AST_ARRAY_LITERAL) {
        Array *elems = arg->as.array.elements;
        if (array_length(elems) != param->count) return false;
        for (size_t i = 0; i < array_length(elems); i++) {
            ASTNode *e = *(ASTNode **)array_get(elems, i);
            if (!arg_matches(s, type_packed_element(param, i), e, e->type)) return false;
        }
        return true;
    }
    if (is_nominal_obj(s, param) && arg && arg->kind == AST_TABLE_LITERAL &&
        table_literal_matches(s, arg, param))
        return true;
    if (param && param->kind == TYPE_ARRAY && arg && arg->kind == AST_ARRAY_LITERAL) {
        if (arg->as.array.repeat)
            return (param->size == 0 || param->size == arg->sema.count) &&
                   arg_matches(s, param->base, arg->as.array.repeat,
                               arg->as.array.repeat->type);
        Array *elems = arg->as.array.elements;
        size_t n = array_length(elems);
        if (param->size != 0 && param->size != n) return false;
        for (size_t i = 0; i < n; i++) {
            ASTNode *e = *(ASTNode **)array_get(elems, i);
            if (!arg_matches(s, param->base, e, e->type)) return false;
        }
        return true;
    }
    return assignable(s, param, argt);
}

/* True if a `{}` literal can be built as `expect`: every member it writes
   exists and each value is assignable, recursing into nested literals. Used
   while resolving overloads, so it reports no diagnostics. */
static bool table_literal_matches(Sema *s, ASTNode *node, Type *expect) {
    if (!expect || expect->kind != TYPE_OBJ) return false;
    if (expect == s->types.object) return true; /* the base object accepts any literal */
    Array *fields = node->as.table.fields;
    for (size_t i = 0; i < array_length(fields); i++) {
        ASTNode *field = *(ASTNode **)array_get(fields, i);
        if (!field) continue;
        if (field->kind == AST_MEMBER_ASSIGN && !field->as.member_assign.is_static)
            continue;   /* an initializer statement, not a member */
        const char *name = table_field_name(field);
        ASTNode *value = table_field_value(field);
        if (field->kind != AST_ASSIGN && field->kind != AST_BIND &&
            field->kind != AST_MEMBER_ASSIGN)
            continue;
        if (!name) return false;
        Symbol *m = expect->members ? scope_lookup_local(expect->members, name) : NULL;
        if (!m) return false;
        if (value && value->kind == AST_TABLE_LITERAL) {
            if (!table_literal_matches(s, value, m->type)) return false;
        } else if (!arg_matches(s, m->type, value, value ? value->type : NULL)) {
            return false;
        }
    }
    return true;
}

/* Pick the overload in `cands` matching the argument types. Exact matches win
   over coercible ones. Returns NULL if none match. */
/* Pick the overload in `cands` matching the argument types. Exact matches win
   over coercible ones. Two candidates that match **exactly** are ambiguous (a
   mistake) and reported. Coercible ties keep the first match, because numeric
   widening routinely makes several overloads fit (e.g. `int(byte)`). `at`,
   `what` and `name` describe the construct for the diagnostic. */
static Symbol *pick_full_overload(Sema *s, Array *cands, Array *args, Type **arg_types,
                             size_t argc, Token at, const char *what, const char *name) {
    /* Pass 1: exact argument types (or an array literal that builds the param). */
    Symbol *best = NULL;
    size_t matches = 0;
    for (size_t i = 0; i < array_length(cands); i++) {
        Symbol *sym = *(Symbol **)array_get(cands, i);
        Type *ft = sym->type;
        if (!ft || ft->kind != TYPE_FUNC || ft->param_count != argc) continue;
        bool ok = true;
        for (size_t j = 0; j < argc; j++) {
            if (ft->params[j] == arg_types[j]) continue;
            ASTNode *arg = args ? *(ASTNode **)array_get(args, j) : NULL;
            if (is_packed_agg(ft->params[j]) && arg && arg->kind == AST_ARRAY_LITERAL &&
                arg_matches(s, ft->params[j], arg, arg_types[j])) continue;
            ok = false;
            break;
        }
        if (ok) {
            if (matches == 0) best = sym;
            matches++;
        }
    }
    if (matches > 1) sema_error(s, at, "ambiguous %s for '%s'", what, name);
    if (matches >= 1) return best;

    Symbol *reference_match = NULL;
    size_t reference_matches = 0;
    for (size_t i = 0; i < array_length(cands); i++) {
        Symbol *candidate = *(Symbol **)array_get(cands, i);
        Type *ft = candidate->type;
        if (!ft || ft->kind != TYPE_FUNC || ft->param_count != argc) continue;
        bool references = false, fits = true;
        for (size_t j = 0; j < argc; j++) {
            references |= type_is_storage_reference(ft->params[j]);
            ASTNode *arg = args ? *(ASTNode **)array_get(args, j) : NULL;
            if (!arg_matches(s, ft->params[j], arg, arg_types[j])) { fits = false; break; }
        }
        if (references && fits) { reference_match = candidate; reference_matches++; }
    }
    if (reference_matches > 1) sema_error(s, at, "ambiguous reference %s for '%s'", what, name);
    if (reference_matches) return reference_match;

    /* Pass 2: coercible argument types (first match wins). */
    for (size_t i = 0; i < array_length(cands); i++) {
        Symbol *sym = *(Symbol **)array_get(cands, i);
        Type *ft = sym->type;
        if (!ft || ft->kind != TYPE_FUNC || ft->param_count != argc) continue;
        bool ok = true;
        for (size_t j = 0; j < argc; j++) {
            ASTNode *arg = args ? *(ASTNode **)array_get(args, j) : NULL;
            if (!arg_matches(s, ft->params[j], arg, arg_types[j])) { ok = false; break; }
        }
        if (ok) return sym;
    }

    return NULL;
}

/* Defaults belong to a declaration, never to the interned function type or
   to a variable that happens to hold the same function value. */
static Array *decl_params(Symbol *sym) {
    ASTNode *d = sym ? sym->decl : NULL;
    if (!d || sym->native_id >= 0) return NULL;
    if (d->kind == AST_ASSIGN && d->as.assign.is_declaration) d = d->as.assign.value;
    else if (d->kind == AST_MEMBER_ASSIGN) d = d->as.member_assign.value;
    return d && d->kind == AST_FUNC_LITERAL ? d->as.func.params : NULL;
}

static size_t parameter_pack_index(Array *params) {
    for (size_t i = 0; i < array_length(params); i++) {
        ASTNode *param = *(ASTNode **)array_get(params, i);
        if (param->as.param.type && param->as.param.type->kind == AST_PACK_EXPANSION) return i;
    }
    return array_length(params);
}

static bool params_accept(Array *params, size_t argc) {
    if (params && parameter_pack_index(params) < array_length(params))
        return argc + 1 >= array_length(params);
    if (!params || argc > array_length(params)) return false;
    for (size_t i = argc; i < array_length(params); i++) {
        ASTNode *p = *(ASTNode **)array_get(params, i);
        if (!p->as.param.default_value) return false;
    }
    return true;
}

static Symbol *pick_overload(Sema *s, Array *cands, Array *args, Type **arg_types,
                             size_t argc, Token at, const char *what, const char *name) {
    Symbol *full = pick_full_overload(s, cands, args, arg_types, argc, at, what, name);
    if (full || strcmp(what, "operator") == 0) {
        check_access(s, full, at);
        return full;
    }
    /* Preserve full-arity resolution, then rank supplied arguments only.
       Default-assisted ties are always diagnosed, including coercible ties. */
    for (int exact = 1; exact >= 0; exact--) {
        Symbol *best = NULL;
        size_t matches = 0;
        for (size_t i = 0; i < array_length(cands); i++) {
            Symbol *sym = *(Symbol **)array_get(cands, i);
            Type *ft = sym->type;
            if (!ft || ft->kind != TYPE_FUNC || argc >= ft->param_count ||
                !params_accept(decl_params(sym), argc)) continue;
            bool ok = true;
            for (size_t j = 0; j < argc; j++) {
                ASTNode *arg = args ? *(ASTNode **)array_get(args, j) : NULL;
                if (ft->params[j] == arg_types[j]) continue;
                if (exact && !(is_packed_agg(ft->params[j]) && arg &&
                               arg->kind == AST_ARRAY_LITERAL)) { ok = false; break; }
                if (!arg_matches(s, ft->params[j], arg, arg_types[j])) { ok = false; break; }
            }
            if (ok) { best = sym; matches++; }
        }
        if (matches > 1) sema_error(s, at, "ambiguous %s for '%s'", what, name);
        if (best) { check_access(s, best, at); return best; }
    }
    return NULL;
}

/* Check in the signature's scope and source unit, including forward calls
   and imported declarations. Never resolve a default in its caller's scope. */
static void check_param_default(Sema *s, ASTNode *p) {
    ASTNode *v = p->as.param.default_value;
    if (!v || p->sema.default_checked) return;
    p->sema.default_checked = true;
    if (!default_syntax(v)) return; /* already diagnosed with the signature */
    const char *saved_file = s->diag->file;
    const char *saved_source = s->diag->source;
    ProgramUnit *unit = unit_for_file(s, p->sema.default_file);
    if (unit) diag_set_source(s->diag, unit->file, unit->source);
    Type *saved_access = s->access_owner;
    s->access_owner = p->sema.access_owner;
    Type *vt = check_expr_as(s, v, p->sema.default_scope, p->type);
    s->access_owner = saved_access;
    if (v->kind == AST_PATH && !(v->sym && v->sym->is_enum_item && v->sym->has_const))
        sema_error(s, v->token, "a parameter default must be a literal or enum constant");
    if (vt && vt->kind != TYPE_UNKNOWN && p->type && p->type->kind != TYPE_UNKNOWN &&
        !assignable(s, p->type, vt))
        sema_error(s, v->token, "parameter default does not match its declared type");
    diag_set_source(s->diag, saved_file, saved_source);
}

/* These expressions have no mutable semantic state: clone their syntax and
   copy the checked literal/path annotations without looking up caller names. */
static ASTNode *copy_default(Sema *s, ASTNode *v) {
    ASTNode *copy = ast_clone(s->arena, v);
    copy->type = v->type;
    copy->sym = v->sym;
    copy->sema = v->sema;
    if (v->kind == AST_UNARY_EXPR) {
        copy->as.unary.operand->type = v->as.unary.operand->type;
        copy->as.unary.operand->sym = v->as.unary.operand->sym;
    }
    return copy;
}

static void append_call_defaults(Sema *s, ASTNode *call) {
    Symbol *sym = call->as.call.callee->sym;
    Array *params = decl_params(sym);
    Array *args = call->as.call.args;
    if (!params_accept(params, array_length(args))) return;
    for (size_t i = array_length(args); i < array_length(params); i++) {
        ASTNode *p = *(ASTNode **)array_get(params, i);
        check_param_default(s, p);
        ASTNode *v = p->as.param.default_value;
        if (!v->type) return; /* an invalid default; compilation already failed */
        ASTNode *copy = copy_default(s, v);
        array_push(args, &copy);
    }
}

/* Record the resolved symbol of every part of a call's callee, the way a value
   path records them (`resolve_path`): a call resolves the chain itself, and
   the language server colours and follows each name from what is recorded.
   Only a chain resolved to its end is kept, so a partial answer never looks
   like a resolved one. */
static void record_callee_syms(Sema *s, ASTNode *callee, Scope *scope) {
    if (!callee || callee->kind != AST_PATH || callee->sema.syms) return;
    Array *parts = callee->as.path.parts;
    size_t n = array_length(parts);
    if (n == 0) return;

    PathSegment *first = (PathSegment *)array_get(parts, 0);
    Symbol *sym = callee->as.path.is_global
                      ? scope_lookup_local(s->global, first->name)
                      : lookup_value_name(s, scope, first->name);
    Array *syms = arena_array_new(s->arena, sizeof(Symbol *));
    for (size_t i = 0; i < n && sym; i++) {
        array_push(syms, &sym);
        if (i + 1 < n) {
            PathSegment *next = (PathSegment *)array_get(parts, i + 1);
            if (!sym->type || !sym->type->members) { sym = NULL; break; }
            sym = scope_lookup_local(sym->type->members, next->name);
        }
    }
    if (sym) {
        callee->sema.syms = syms;
        for (size_t i = 0; i < array_length(syms); i++) {
            Symbol *part = *(Symbol **)array_get(syms, i);
            if (i + 1 < array_length(syms) || !part->type || part->type->kind != TYPE_FUNC)
                check_access(s, part, ((PathSegment *)array_get(parts, i))->tok);
        }
    }
}

/* Pick the overload of a called path that matches the argument types.
   `T(args)` is sugar for `T::new(args)` when the callee names a type. */
static Type *resolve_call_overload(Sema *s, ASTNode *callee, Array *args,
                                   Type **arg_types, size_t argc, Scope *scope) {
    record_callee_syms(s, callee, scope);
    Array *parts = callee->as.path.parts;
    size_t n = array_length(parts);
    if (n == 0) return NULL;

    PathSegment *first = (PathSegment *)array_get(parts, 0);
    Symbol *named = callee->as.path.is_global
                        ? scope_lookup_local(s->global, first->name)
                        : lookup_value_name(s, scope, first->name);
    note_capture(s, named); /* callee resolution bypasses resolve_path's value read */
    if (named && named->is_global && named->kind == SYM_VALUE && s->func_depth > 0)
        named->global_lifetime_dynamic = true;
    if (moved_reference(named)) {
        sema_error(s, first->tok, "'%s' refers to an owned local that was already moved",
                   named->name);
        return s->types.unknown;
    }
    /* Calling a function value borrows its closure for the call. */
    if (n != 1 || !named || !named->type || named->type->kind != TYPE_FUNC)
        ownership_escape_site(s, named, first->tok);
    /* A generic function: `f<...>(...)` names the type arguments, otherwise
       they are inferred from the call's arguments. */
    if (n == 1) {
        if (named && named->is_global && named->kind == SYM_VALUE &&
            s->func_depth > 0 && !callee->as.path.is_global) {
            sema_error(s, callee->token,
                       "'%s' is a global; inside a function read it as '$%s'",
                       first->name, first->name);
            return s->types.unknown;
        }
        if (named && named->is_generic) {
            Symbol *isym = resolve_generic_call(s, named, first->type_args, arg_types,
                                                argc, scope, callee->token, NULL);
            if (!isym) return s->types.unknown;
            callee->sym = isym;
            callee->type = isym->type;
            return isym->type;
        }
    }

    /* `Box<int>(...)`: the arguments name the instance to construct. */
    Type *inst = NULL;
    if (n == 1 && first->type_args) {
        inst = resolve_type_args(s, named, first->type_args, scope, callee->token);
        if (!inst || inst->kind == TYPE_UNKNOWN) return s->types.unknown;
    }

    /* `T(args)` is sugar for `T::new(args)`. A type that defines no `::new`
       has no constructor, and a call with no matching overload is an error.
       Inline structs also have intrinsic zero and positional initialization
       when no explicit constructor matches. */
    Symbol *callee_sym = resolve_path_symbol(parts, n, scope);
    /* A path that starts with the enclosing declared type's own name, for a
       member type whose name is not in the global scope — `Box::new(...)` or
       `Box()` inside `Terminal::Box` (`plans/qualified_type_declarations.md`). */
    if (!callee_sym && !callee->as.path.is_global) {
        Symbol *own = owner_name_symbol(s, first->name);
        if (own) callee_sym = walk_path_from(own, parts, n);
    }
    Type *ctor_owner = inst
                           ? inst
                           : ((callee_sym && callee_sym->kind == SYM_TYPE) ? callee_sym->type
                                                                           : NULL);
    if (ctor_owner) {
        if (callee->as.path.is_global) {
            sema_error(s, callee->token,
                       "'%s' is a type, and '$' names a global value",
                       callee_sym ? callee_sym->name : "?");
            return s->types.unknown;
        }
        Type *tt = ctor_owner;
        if (tt->is_namespace) {
            sema_error(s, callee->token, "namespace '%s' cannot be constructed", tt->name);
            return s->types.unknown;
        }
        if (tt->is_template) {
            sema_error(s, callee->token, "'%s' expects type arguments ('%s<...>')",
                       tt->name, tt->name);
            return s->types.unknown;
        }
        const char *tname = tt->name ? tt->name : (callee_sym ? callee_sym->name : "?");
        Array *ctors = arena_array_new(s->arena, sizeof(Symbol *));
        if (tt->members) collect_scope_symbols(tt->members, "new", ctors);
        Symbol *ctor = array_length(ctors)
                           ? pick_overload(s, ctors, args, arg_types, argc,
                                           callee->token, "constructor", tname)
                           : NULL;
        if (ctor) {
            callee->sym = ctor;
            return ctor->type;
        }
        if (tt->kind == TYPE_PACKED && argc == 0) return tt; /* zero-init */
        if (is_packed_agg(tt)) return tt; /* checked field-by-field by the caller */
        /* A scalar without a declared constructor uses the existing numeric
           conversion instruction. Keep declared integer constructors and their
           checked float conversions. Float literals take a float target whole,
           so double(0.1) does not round through float. */
        if (is_numeric(tt) && argc == 1 && (is_float_type(tt) || !array_length(ctors))) {
            Type *at = arg_types[0];
            if (!at || at->kind == TYPE_UNKNOWN) return s->types.unknown;
            if (!is_numeric(at) || (!is_float_type(tt) && is_float_type(at))) {
                char got[64];
                type_str(at, got, sizeof(got));
                sema_error(s, callee->token, "cannot convert '%s' to '%s'", got, tname);
                return s->types.unknown;
            }
            if (is_float_type(tt)) adapt_literal_to(s, *(ASTNode **)array_get(args, 0), tt);
            return tt;
        }
        if (array_length(ctors) == 0) {
            sema_error(s, callee->token, "type '%s' has no constructor", tname);
        } else {
            sema_error(s, callee->token, "no matching constructor for '%s'", tname);
        }
        return tt; /* report once; keep the type for error recovery */
    }

    Array *cands = arena_array_new(s->arena, sizeof(Symbol *));
    if (n == 1) {
        const char *name = ((PathSegment *)array_get(parts, 0))->name;
        if (callee->as.path.is_global) {
            /* `$f(...)` names a global function, whatever shadows it locally. */
            collect_scope_symbols(s->global, name, cands);
        } else if (receiver_local(s, scope, name)) {
            for (Symbol *local = receiver_local(s, scope, name); local; local = local->next)
                array_push(cands, &local);
        } else {
            for (Scope *sc = scope; sc; sc = sc->parent) {
                size_t before = array_length(cands);
                collect_scope_symbols(sc, name, cands);
                if (array_length(cands) > before) break; /* nearest scope shadows */
            }
        }
    } else {
        /* `value::member` reads the value's type: inside a function a global
           value still needs `$` (a type name does not). */
        if (!callee->as.path.is_global && s->func_depth > 0) {
            PathSegment *f0 = (PathSegment *)array_get(parts, 0);
            Symbol *fs = scope_lookup(scope, f0->name);
            if (fs && fs->is_global && fs->kind == SYM_VALUE) {
                sema_error(s, callee->token,
                           "'%s' is a global; inside a function read it as '$%s'",
                           f0->name, f0->name);
                return s->types.unknown;
            }
        }
        Type *owner = resolve_prefix_type(s, parts, n - 1, scope, callee->token);
        /* An unresolvable prefix was already reported (a wrong type-argument
           count, say). Stop here: the caller would otherwise re-resolve the
           callee and report it a second time (finding 11). */
        if (owner && owner->kind == TYPE_UNKNOWN) return owner;
        if (owner && owner->members) {
            const char *name = ((PathSegment *)array_get(parts, n - 1))->name;
            collect_scope_symbols(owner->members, name, cands);
            PathSegment *last = array_get(parts, n - 1);
            for (size_t i = 0; i < array_length(cands); i++) {
                Symbol *member = *(Symbol **)array_get(cands, i);
                if (member && member->is_static != last->is_static) {
                    sema_error(s, last->tok, "use '%s' to access %s member '%s'",
                               member->is_static ? "::" : ".",
                               member->is_static ? "a static" : "an instance", name);
                    return s->types.unknown;
                }
            }

        }
    }
    /* A generic function member is instantiated, never picked directly. (Its own
       call forms are handled above; the `value::name(...)` path has no fallback
       yet, so excluding it gives a clear error rather than a call to a
       template.) */
    for (size_t i = array_length(cands); i > 0; i--) {
        Symbol *cs = *(Symbol **)array_get(cands, i - 1);
        if (cs && cs->is_generic) array_remove(cands, i - 1, NULL);
    }
    if (array_length(cands) == 0) return NULL;
    const char *cname = ((PathSegment *)array_get(parts, n - 1))->name;
    Symbol *chosen = pick_overload(s, cands, args, arg_types, argc,
                                   callee->token, "overload", cname);
    if (chosen) callee->sym = chosen;
    return chosen ? chosen->type : NULL;
}

/* True for the comparison operators. */
static bool is_comparison(TokenKind k) {
    return k == TOKEN_EQUAL_EQUAL || k == TOKEN_BANG_EQUAL ||
           k == TOKEN_LT || k == TOKEN_GT ||
           k == TOKEN_LESS_EQUAL || k == TOKEN_GREATER_EQUAL;
}

/* The static member that implements `op` for `t`, or NULL when the type has
   none — then the built-in comparison applies. */
static Symbol *comparison_member(Type *t, TokenKind op) {
    if (!t || t->kind != TYPE_OBJ || !t->members) return NULL;
    const char *name = (op == TOKEN_EQUAL_EQUAL || op == TOKEN_BANG_EQUAL) ? "==" : "<";
    Symbol *m = scope_lookup_local(t->members, name);
    if (!m || m->kind != SYM_MEMBER || !m->is_static) return NULL;
    if (!m->type || m->type->kind != TYPE_FUNC) return NULL;
    return m;
}

/* Rewrite `a op b` into the call that implements it: `T::==(a, b)`, `T::<(b, a)`
   for `>`, and `not` around the call for the negated operators. The operands are
   reused as they are (they are already checked), and codegen sees an ordinary
   call to a static member. */
static void rewrite_comparison(Sema *s, ASTNode *node, Symbol *member) {
    check_access(s, member, node->token);
    TokenKind op = node->as.binary.op.kind;
    ASTNode *left = node->as.binary.left;
    ASTNode *right = node->as.binary.right;
    bool negate = op == TOKEN_BANG_EQUAL || op == TOKEN_LESS_EQUAL ||
                  op == TOKEN_GREATER_EQUAL;
    if (op == TOKEN_GT || op == TOKEN_LESS_EQUAL) {
        ASTNode *swap = left;
        left = right;
        right = swap;
    }

    ASTNode *callee = ast_node_new(s->arena, AST_PATH, node->token);
    callee->as.path.parts = arena_array_new(s->arena, sizeof(PathSegment));
    PathSegment seg;
    seg.name = (char *)member->name;
    seg.is_static = true;
    seg.type_args = NULL;
    array_push(callee->as.path.parts, &seg);
    callee->as.path.is_global = false;
    callee->sym = member;
    callee->type = member->type;

    ASTNode *call = ast_node_new(s->arena, AST_CALL, node->token);
    call->as.call.callee = callee;
    call->as.call.args = arena_array_new(s->arena, sizeof(ASTNode *));
    array_push(call->as.call.args, &left);
    array_push(call->as.call.args, &right);
    call->type = member->type->ret;

    /* `a != b` is `not T::==(a, b)`, and the same shape for `<=` and `>=`. */
    Token not_tok;
    not_tok.kind = TOKEN_IDENTIFIER;
    not_tok.start = "not";
    not_tok.length = 3;
    not_tok.line = node->token.line;
    not_tok.message = NULL;
    if (!negate) {
        ASTNode *inner = ast_node_new(s->arena, AST_UNARY_EXPR, node->token);
        inner->as.unary.op = not_tok;
        inner->as.unary.operand = call;
        inner->type = s->types.bool_type;
        call = inner;
    }
    node->kind = AST_UNARY_EXPR;
    node->as.unary.op = not_tok;
    node->as.unary.operand = call;
    node->type = s->types.bool_type;
}

/* True if `t` is the contextual keyword `kw`. */
static bool token_is_word(Token t, const char *kw) {
    size_t len = strlen(kw);
    return t.kind == TOKEN_IDENTIFIER && t.length == len && memcmp(t.start, kw, len) == 0;
}

/* The member name of a binary operator (`+` -> "+"). */
static const char *binary_op_name(TokenKind k) {
    switch (k) {
        case TOKEN_PLUS:    return "+";
        case TOKEN_MINUS:   return "-";
        case TOKEN_STAR:    return "*";
        case TOKEN_SLASH:   return "/";
        case TOKEN_PERCENT: return "%";
        case TOKEN_AMP:     return "&";
        case TOKEN_PIPE:    return "|";
        case TOKEN_CARET:   return "^";
        case TOKEN_SHIFT_LEFT:  return "<<";
        case TOKEN_SHIFT_RIGHT: return ">>";
        default:            return "?";
    }
}

/* A call node `T::name(arg0, arg1)` for an operator overload. */
static ASTNode *make_op_call(Sema *s, Type *owner, const char *name, Symbol *ov,
                             ASTNode *arg0, ASTNode *arg1, Token tok) {
    ASTNode *callee = ast_node_new(s->arena, AST_PATH, tok);
    callee->as.path.parts = arena_array_new(s->arena, sizeof(PathSegment));
    PathSegment tseg = { (char *)owner->name, false, NULL, tok };
    array_push(callee->as.path.parts, &tseg);
    PathSegment oseg = { (char *)name, true, NULL, tok };
    array_push(callee->as.path.parts, &oseg);
    callee->sema.syms = arena_array_new(s->arena, sizeof(Symbol *));
    array_push(callee->sema.syms, &ov);
    callee->sym = ov;
    callee->type = ov->type;

    ASTNode *call = ast_node_new(s->arena, AST_CALL, tok);
    call->as.call.callee = callee;
    call->as.call.args = arena_array_new(s->arena, sizeof(ASTNode *));
    array_push(call->as.call.args, &arg0);
    array_push(call->as.call.args, &arg1);
    call->type = (ov->type && ov->type->kind == TYPE_FUNC) ? ov->type->ret
                                                           : s->types.unknown;
    return call;
}

/* Resolve a binary expression in place: a call `T::op(l, r)` when the left
   operand's type defines the operator, else the built-in operator. `err_tok`
   and `err_name` name the operator in the "cannot apply" message (a compound
   assignment reports `+=` even though it resolves the binary `+`). */
static void resolve_binary(Sema *s, ASTNode *node, Type *lt, Type *rt,
                           Token err_tok, const char *err_name) {
    Token op = node->as.binary.op;
    ASTNode *l = node->as.binary.left;
    ASTNode *r = node->as.binary.right;
    const char *opname = binary_op_name(op.kind);

    Symbol *ov = NULL;
    bool has_op = false;
    if (lt && lt->members) {
        Array *cands = arena_array_new(s->arena, sizeof(Symbol *));
        collect_scope_symbols(lt->members, opname, cands);
        if (array_length(cands) > 0) {
            has_op = true;
            Type *argt[2] = { lt, rt };
            ov = pick_overload(s, cands, NULL, argt, 2, op, "operator", opname);
            if (!ov) {
                char got[64];
                type_str(rt, got, sizeof(got));
                sema_error(s, op, "no matching '%s' operator for '%s' and '%s'",
                           opname, lt->name, got);
            }
        }
    }

    if (ov) {
        ASTNode *call = make_op_call(s, lt, opname, ov, l, r, op);
        node->kind = AST_CALL;
        node->as.call = call->as.call;
        node->type = call->type;
        node->sym = NULL;
        return;
    }
    if (has_op) {
        node->type = s->types.unknown; /* reported above */
        return;
    }

    /* `+` on two Strings concatenates — the same native interpolation uses.
       A String with anything else stays an error: there is no implicit
       `to_str`. */
    if (op.kind == TOKEN_PLUS && lt == s->types.string && rt == s->types.string) {
        node->type = s->types.string;
        return;
    }

    /* Shifts: the result is the left operand's type — a shift never widens the
       value. The count may be any integer; it is read as a 64-bit value at run
       time, so `x << 63` needs a 64-bit value. */
    if (op.kind == TOKEN_SHIFT_LEFT || op.kind == TOKEN_SHIFT_RIGHT) {
        if (lt && lt->is_bool) lt = s->types.int_type;
        if (lt && lt->kind != TYPE_UNKNOWN && (!is_numeric(lt) || is_float_type(lt))) {
            char got[64];
            type_str(lt, got, sizeof(got));
            sema_error(s, err_tok, "'%s' needs an integer value, got '%s'",
                       opname, got);
            node->type = s->types.unknown;
            return;
        }
        if (rt && rt->kind != TYPE_UNKNOWN && (!is_numeric(rt) || is_float_type(rt))) {
            char got[64];
            type_str(rt, got, sizeof(got));
            sema_error(s, err_tok, "'%s' needs an integer shift count, got '%s'",
                       opname, got);
            node->type = s->types.unknown;
            return;
        }
        /* A constant count outside the value's width is a compile error; a
           computed one is a runtime error (see the VM). */
        if (lt && lt->kind != TYPE_UNKNOWN) {
            bool neg;
            unsigned long long mag;
            if (literal_int_value(r, &neg, &mag)) {
                unsigned long long width = (unsigned long long)lt->size * 8;
                if (neg || mag >= width) {
                    char tn[64];
                    type_str(lt, tn, sizeof(tn));
                    sema_error(s, err_tok,
                               "shift count %s%llu is out of range for '%s' (0..%llu)",
                               neg ? "-" : "", mag, tn, width - 1);
                }
            }
        }
        node->type = lt ? lt : s->types.unknown;
        return;
    }

    if (lt && lt->kind != TYPE_UNKNOWN && rt && rt->kind != TYPE_UNKNOWN &&
        (!is_numeric(lt) || !is_numeric(rt))) {
        char a[64], b[64];
        type_str(lt, a, sizeof(a));
        type_str(rt, b, sizeof(b));
        sema_error(s, err_tok, "cannot apply '%s' to '%s' and '%s'", err_name, a, b);
        node->type = s->types.unknown;
        return;
    }
    node->type = promote(s, lt, rt, op);
}

/* A `break` that leaves this loop: a nested loop owns its own breaks, and a
   nested function is a separate body. */
static bool stmt_has_break(ASTNode *node) {
    if (!node) return false;
    switch (node->kind) {
        case AST_BREAK:
            return true;
        case AST_BLOCK: {
            Array *stmts = node->as.block.stmts;
            for (size_t i = 0; i < array_length(stmts); i++)
                if (stmt_has_break(*(ASTNode **)array_get(stmts, i))) return true;
            return false;
        }
        case AST_IF:
            return stmt_has_break(node->as.if_stmt.then_branch) ||
                   stmt_has_break(node->as.if_stmt.else_branch);
        case AST_FOR:
            return stmt_has_break(node->as.for_stmt.body);
        case AST_SWITCH: {
            /* A `break` in a case body leaves an enclosing loop: a switch is not
               a loop, so it does not own its breaks. */
            Array *cases = node->as.switch_stmt.cases;
            for (size_t i = 0; i < array_length(cases); i++) {
                ASTNode *c = *(ASTNode **)array_get(cases, i);
                if (stmt_has_break(c->as.case_stmt.body)) return true;
            }
            return stmt_has_break(node->as.switch_stmt.default_body);
        }
        default:
            return false;
    }
}

static bool stmt_terminates(Sema *s, ASTNode *stmt);

/* Defined with the switch checks below; `stmt_terminates` needs it sooner. */
static bool enum_cases_cover(Type *et, Array *cases, Symbol **missing);

/* A condition that is a constant true (`while 1`), so the loop never falls
   through. Understands the literal spellings (`0x1`, `0b1`). */
static bool cond_is_true(ASTNode *cond) {
    /* A missing condition is always true: `for (;;)` (Decision 5). */
    if (!cond) return true;
    bool neg;
    unsigned long long mag;
    if (!literal_int_value(cond, &neg, &mag)) return false;
    return mag != 0;
}

/* True if control cannot fall out of `stmt`: it always returns, or it is a
   `while` over a constant true with no `break` leaving it, or a switch whose
   every case leaves (see the AST_SWITCH case for what counts as total). */
static bool stmt_terminates(Sema *s, ASTNode *stmt) {
    if (!stmt) return false;
    switch (stmt->kind) {
        case AST_RETURN:
            return true;
        case AST_BLOCK: {
            Array *stmts = stmt->as.block.stmts;
            for (size_t i = 0; i < array_length(stmts); i++)
                if (stmt_terminates(s, *(ASTNode **)array_get(stmts, i))) return true;
            return false;
        }
        case AST_IF: {
            ASTNode *els = stmt->as.if_stmt.else_branch;
            return els && stmt_terminates(s, stmt->as.if_stmt.then_branch) &&
                   stmt_terminates(s, els);
        }
        case AST_WHILE: {
            return cond_is_true(stmt->as.while_stmt.cond) &&
                   !stmt_has_break(stmt->as.while_stmt.body);
        }
        case AST_FOR: {
            return cond_is_true(stmt->as.for_stmt.cond) &&
                   !stmt_has_break(stmt->as.for_stmt.body);
        }
        case AST_SWITCH: {
            /* Every case body must leave, and no value may fall through: a
               `default`, or every item of an enum value covered. */
            Array *cases = stmt->as.switch_stmt.cases;
            for (size_t i = 0; i < array_length(cases); i++) {
                ASTNode *c = *(ASTNode **)array_get(cases, i);
                if (!stmt_terminates(s, c->as.case_stmt.body)) return false;
            }
            ASTNode *dflt = stmt->as.switch_stmt.default_body;
            if (dflt) return stmt_terminates(s, dflt);
            Type *st = stmt->as.switch_stmt.expr ? stmt->as.switch_stmt.expr->type : NULL;
            return st && st->kind == TYPE_ENUM && enum_cases_cover(st, cases, NULL);
        }
        default:
            return false;
    }
}

static void check_func_body(Sema *s, ASTNode *func, Scope *parent) {
    /* A literal nested in another body is not visited by `collect_defs`, so its
       type is computed here. Without it the return type would default to
       `void` and every `return expr` would be an error. */
    if (!func->type) {
        expand_function_parameters(s, func, parent);
        func->type = func_type_from_params(s, func->as.func.params,
                                           func->as.func.ret_type,
                                           parent, true);
    }
    Type *ft = func->type;
    Scope *scope = scope_new(s->arena, parent);

    /* Give this body an id and put its literal on the stack, so that a capture
       is attributed to every function nested inside the declared variable. */
    int my_id = ++s->func_seq;
    func->sema.func_id = my_id;
    array_push(s->func_stack, &func);
    int saved_func = s->cur_func;
    s->cur_func = my_id;

    for (size_t i = 0; i < array_length(func->as.func.move_captures); i++)
        check_expr(s, *(ASTNode **)array_get(func->as.func.move_captures, i), parent);
    Array *params = func->as.func.params;
    for (size_t i = 0; i < array_length(params); i++) {
        ASTNode *p = *(ASTNode **)array_get(params, i);
        Type *pt = (ft && i < ft->param_count) ? ft->params[i] : s->types.unknown;
        p->type = pt;
        check_param_default(s, p);
        if (p->as.param.name) {
            if (strcmp(p->as.param.name, "self") == 0 && !(func->sema.is_method && i == 0))
                sema_error(s, p->token, "'self' is reserved for the instance receiver");
            /* Parameters may not reuse type names. */
            if (p->as.param.type && lookup_type_name_own_unit(s, scope, p->as.param.name))
                sema_error(s, p->token, "cannot reuse the type name '%s' as a parameter",
                           p->as.param.name);
            p->sym = define_value(s, scope, p->as.param.name, pt, p->token);
            if (p->sym) p->sym->decl = p;
            if (p->sym && func->sema.is_method && i == 0) p->sym->is_receiver = true;
            if (p->sym && !false && type_is_tagged(pt))
                p->sym->borrowed_parameter_value = true;
            if (p->sym && false && type_is_tagged(pt)) {
                p->sym->is_owned = true;
                p->sym->ownership_root = p->sym;
                p->sym->decl = p;
            }
            /* An ownership-taking array parameter owns what its slots hold:
               the caller proved the values when it passed the array. */
            if (p->sym && false && pt && pt->kind == TYPE_ARRAY)
                p->sym->owns_array_slots = true;
            if (p->sym && pt->kind == TYPE_FUNC) p->sym->is_callback_parameter = true;
        }
    }

    if (func->sema.pack_name) {
        Symbol *pack = define_value(s, scope, func->sema.pack_name, s->types.unknown, func->token);
        if (pack) pack->value_pack = func->sema.pack_params;
    }

    /* A method's receiver is its first parameter when that parameter is the
       enclosing type; bare sibling names inside the body mean its members. A
       nested function inherits the receiver unless it declares one itself. */
    Symbol *saved_receiver = s->cur_receiver;
    if (func->sema.is_method && array_length(params) > 0) {
        ASTNode *p0 = *(ASTNode **)array_get(params, 0);
        if (p0->sym && p0->type == s->cur_owner) s->cur_receiver = p0->sym;
    }

    func->sema.access_owner = s->access_owner;
    func->sema.implicit_receiver = scope_lookup(scope, "self") == s->cur_receiver ? s->cur_receiver : NULL;
    Type *saved = s->current_ret;
    s->current_ret = ft ? ft->ret : s->types.void_type;
    int saved_loops = s->loop_depth;
    s->loop_depth = 0;   /* `break` cannot cross a function boundary */
    int saved_default = s->in_default;
    s->in_default = 0;   /* a body is code, not a member's initializer */
    s->func_depth++;
    check_block(s, func->as.func.body, scope);
    infer_receiver_result(s, func);

    s->func_depth--;
    s->loop_depth = saved_loops;
    s->in_default = saved_default;
    s->current_ret = saved;
    s->cur_func = saved_func;
    s->cur_receiver = saved_receiver;
    array_pop(s->func_stack, NULL);

    /* A function returning a value must not be able to reach its end without
       returning one (the caller would read an uninitialized slot). */
    if (ft && ft->ret && ft->ret->kind != TYPE_VOID && ft->ret->kind != TYPE_UNKNOWN &&
        func->as.func.body && func->as.func.body->kind == AST_BLOCK &&
        !stmt_terminates(s, func->as.func.body)) {
        char ret[64];
        type_str(ft->ret, ret, sizeof(ret));
        sema_error(s, func->token,
                   "function returning '%s' may fall off the end without returning a value", ret);
    }
}

/* If `owner` has a member `name` whose type is still unknown, set it to `vt`.
   Refines members declared with a plain value (e.g. `::stdout = 1`), which the
   collect phase could only record as unknown. */
static void refine_member(Type *owner, const char *name, Type *vt) {
    if (!owner || !owner->members || !name || !vt) return;
    Symbol *sym = scope_lookup_local(owner->members, name);
    if (sym && sym->type && sym->type->kind == TYPE_UNKNOWN) sym->type = vt;
}

/* Lay out an array literal as a packed aggregate: check the element count and
   types, then give the literal the packed type. */
static void coerce_packed_literal(Sema *s, ASTNode *node, Type *expect) {
    if (node->as.array.repeat) return;   /* `[expr; n]` is always a heap array */
    Array *elems = node->as.array.elements;
    size_t n = array_length(elems);
    if (n != expect->count) {
        sema_error(s, node->token, "'%s' needs %zu element%s, got %zu",
                   expect->name, expect->count, expect->count == 1 ? "" : "s", n);
        node->type = expect;
        return;
    }
    if (!expect->packed_fields && expect->members) {
        for (size_t i = 0; i < array_length(expect->members->symbols); i++) {
            Symbol *alias = *(Symbol **)array_get(expect->members->symbols, i);
            if (!alias->is_static && !alias->is_method) check_access(s, alias, node->token);
        }
    }
    for (size_t i = 0; i < n; i++) {
        ASTNode *e = *(ASTNode **)array_get(elems, i);
        if (expect->packed_fields)
            check_access(s, *(Symbol **)array_get(expect->packed_fields, i), e->token);
        Type *et = type_packed_element(expect, i);
        if (e->kind == AST_ARRAY_LITERAL && is_packed_agg(et))
            coerce_packed_literal(s, e, et);
        Type *literal = adapt_literal_to(s, e, et);
        if (!assignable(s, et, literal ? literal : e->type)) {
            char want[64], got[64];
            type_str(et, want, sizeof(want));
            type_str(e->type, got, sizeof(got));
            sema_error(s, e->token, "element %zu expects '%s', got '%s'", i + 1, want, got);
        }
    }
    node->type = expect;
}

/* Re-type an array literal as the expected array type. Each element is checked
   against the expected element type (so nested literals coerce), and the count
   must match when the expected length is known. */
static void coerce_array_literal(Sema *s, ASTNode *node, Type *expect, Scope *scope) {
    node->type = expect;
    Type *et = expect->base;

    if (node->as.array.repeat) {
        ASTNode *e = node->as.array.repeat;
        long long cval = -1;
        if (expect->size != 0 &&
            !(int_const_value(node->as.array.count_expr, &cval) && cval >= 0))
            sema_error(s, node->token,
                       "a fixed-size array needs a constant repeat count");
        else if (expect->size != 0 && expect->size != (size_t)cval)
            sema_error(s, node->token, "expected %zu element%s, got %lld",
                       expect->size, expect->size == 1 ? "" : "s", cval);
        Type *at = adapt_literal_to(s, e, et);
        if (!at)
            at = (e->kind == AST_ARRAY_LITERAL || e->kind == AST_TABLE_LITERAL)
                     ? check_expr_as(s, e, scope, et) : e->type;
        if (!assignable(s, et, at)) {
            char want[64], got[64];
            type_str(et, want, sizeof(want));
            type_str(at, got, sizeof(got));
            sema_error(s, e->token, "element expects '%s', got '%s'", want, got);
        }
        return;
    }

    Array *elems = node->as.array.elements;
    size_t n = array_length(elems);
    if (expect->size != 0 && expect->size != n)
        sema_error(s, node->token, "expected %zu element%s, got %zu",
                   expect->size, expect->size == 1 ? "" : "s", n);
    for (size_t i = 0; i < n; i++) {
        ASTNode *e = *(ASTNode **)array_get(elems, i);
        /* A literal element takes the element type when the value fits, the
           way a scalar binding does (`byte[] bs = [1, 2, 3]`); a value that
           does not fit is reported by `adapt_literal_to` itself. */
        Type *at = adapt_literal_to(s, e, et);
        if (!at)
            at = (e->kind == AST_ARRAY_LITERAL || e->kind == AST_TABLE_LITERAL)
                     ? check_expr_as(s, e, scope, et) : e->type;
        if (!assignable(s, et, at)) {
            char want[64], got[64];
            type_str(et, want, sizeof(want));
            type_str(at, got, sizeof(got));
            sema_error(s, e->token, "element %zu expects '%s', got '%s'", i + 1, want, got);
        }
    }
}

/* Re-type a `{}` literal as the expected nominal object and point every field
   at the target's member, so it is built with the target's layout. A member the
   literal omits is left zeroed by OP_NEWOBJ, which makes `{}` a default value. */
static void coerce_table_literal(Sema *s, ASTNode *node, Type *expect) {
    node->type = expect;
    Array *fields = node->as.table.fields;
    for (size_t i = 0; i < array_length(fields); i++) {
        ASTNode *field = *(ASTNode **)array_get(fields, i);
        if (!field) continue;
        const char *name = table_field_name(field);
        if (!name) continue;
        Symbol *m = expect->members ? scope_lookup_local(expect->members, name) : NULL;
        if (!m) {
            sema_error(s, field->token, "type '%s' has no member '%s'", expect->name, name);
            continue;
        }
        if (field->is_private)
            sema_error(s, field->token, "private modifiers belong in the type declaration");
        check_access(s, m, field->token);
        field->sym = m;
        if (m->type && m->type->kind == TYPE_ARRAY) m->field_replaced = true;
        field->type = m->type;
        if (m->is_method && m->type && m->type->kind == TYPE_FUNC)
            m->function_reassigned = true;
    }
}

/* Every value a coerced literal writes must be assignable to its member. */
static void check_coerced_members(Sema *s, ASTNode *node) {
    Array *fields = node->as.table.fields;
    for (size_t i = 0; i < array_length(fields); i++) {
        ASTNode *field = *(ASTNode **)array_get(fields, i);
        if (!field || !field->sym) continue;
        ASTNode *value = table_field_value(field);
        if (!value || !value->type) continue;
        if (!assignable(s, field->sym->type, value->type)) {
            char want[64], got[64];
            type_str(field->sym->type, want, sizeof(want));
            type_str(value->type, got, sizeof(got));
            sema_error(s, value->token, "cannot assign '%s' to '%s'", got, want);
        }
    }
}

/* Check `node` against an expected type. An array literal whose expected type
   is a packed aggregate is laid out element-wise and takes that type, so
   `vec2i v = [3, 4]` and `return [x, y]` build packed values. A `{}` literal
   whose expected type is an object takes that type too, so a nominal object can
   be constructed (`test t = { x = 1 }`) with no runtime conversion. */
/* A conditional can be checked first to choose an overload, then again with
   its parameter's expected type. Reuse checked calls: checking one twice can
   insert a method receiver twice. Literals can still take the expected type. */
static Type *check_conditional_branch(Sema *s, ASTNode *v, Scope *scope, Type *expect) {
    if (!v->type || v->kind == AST_CONDITIONAL_EXPR ||
        v->kind == AST_ARRAY_LITERAL || v->kind == AST_TABLE_LITERAL)
        return expect ? check_expr_as(s, v, scope, expect) : check_expr(s, v, scope);
    Type *literal = expect ? adapt_literal_to(s, v, expect) : NULL;
    return literal ? literal : v->type;
}

static Type *check_conditional(Sema *s, ASTNode *node, Scope *scope, Type *expect) {
    ASTNode *cond = node->as.conditional.cond;
    ASTNode *yes = node->as.conditional.then_expr;
    ASTNode *no = node->as.conditional.else_expr;
    Type *ct = cond->type ? cond->type : check_expr(s, cond, scope);
    if (is_void_type(ct))
        sema_error(s, cond->token, "cannot use a value of type 'void' as a condition");
    else if (is_packed_agg(ct))
        sema_error(s, cond->token, "cannot test struct value '%s'", ct->name);
    Type *yt = check_conditional_branch(s, yes, scope, expect);
    Type *nt = check_conditional_branch(s, no, scope, expect);
    Type *result = s->types.unknown;
    if (is_void_type(yt) || is_void_type(nt)) {
        sema_error(s, node->token, "conditional branches must produce values, not 'void'");
    } else if (expect && expect->kind != TYPE_UNKNOWN) {
        if (!assignable(s, expect, yt) || !assignable(s, expect, nt))
            sema_error(s, node->token, "conditional branch does not match the expected type");
        result = expect;
    } else if (!yt || !nt || yt->kind == TYPE_UNKNOWN || nt->kind == TYPE_UNKNOWN) {
        result = s->types.unknown;
    } else if (yt == nt) {
        result = yt;
    } else if (yt->kind == TYPE_NULL && type_is_tagged(nt)) {
        result = nt;
    } else if (nt->kind == TYPE_NULL && type_is_tagged(yt)) {
        result = yt;
    } else if (is_numeric(yt) && is_numeric(nt) &&
               yt->kind != TYPE_ENUM && nt->kind != TYPE_ENUM) {
        adapt_operand_literal(s, yes, &yt, nt);
        adapt_operand_literal(s, no, &nt, yt);
        result = promote(s, yt, nt, node->token);
    } else if ((yt == s->types.object && type_is_tagged(nt)) ||
               (nt == s->types.object && type_is_tagged(yt))) {
        result = s->types.object;
    } else {
        char a[64], b[64];
        type_str(yt, a, sizeof a);
        type_str(nt, b, sizeof b);
        sema_error(s, node->token, "incompatible conditional branches '%s' and '%s'", a, b);
    }
    node->type = result;
    return result;
}

static Type *check_expr_as(Sema *s, ASTNode *node, Scope *scope, Type *expect) {
    /* An inferred member has no target type yet. In particular it must not
       cause a reference initializer to be implicitly read as a value. */
    if (expect && expect->kind == TYPE_UNKNOWN) expect = NULL;
    require_value_layout(s, expect, node ? node->token : (Token){0});
    if (node && node->kind == AST_CONDITIONAL_EXPR)
        return check_conditional(s, node, scope, expect);
    if (node && node->kind == AST_ARRAY_LITERAL && !node->as.array.repeat &&
        is_packed_agg(expect)) {
        Array *elements = node->as.array.elements;
        for (size_t i = 0; i < array_length(elements); i++) {
            ASTNode *element = *(ASTNode **)array_get(elements, i);
            Type *et = type_packed_element(expect, i);
            if (et) check_expr_as(s, element, scope, et);
            else check_expr(s, element, scope);
        }
        coerce_packed_literal(s, node, expect);
        return expect;
    }
    bool coerce_obj = node && node->kind == AST_TABLE_LITERAL && is_nominal_obj(s, expect);
    if (node && node->kind == AST_ARRAY_LITERAL && !node->as.array.repeat && expect &&
        expect->kind == TYPE_ARRAY && expect->base->kind == TYPE_OBJ) {
        for (size_t i = 0; i < array_length(node->as.array.elements); i++) {
            ASTNode *e = *(ASTNode **)array_get(node->as.array.elements, i);
            check_expr_as(s, e, scope, expect->base);
            record_borrow_escape(s, e, scope, true);
        }
        coerce_array_literal(s, node, expect, scope);
        return expect;
    }
    if (coerce_obj) coerce_table_literal(s, node, expect);

    Type *t = check_expr(s, node, scope);
    if (coerce_obj) check_coerced_members(s, node);

    if (node && expect && type_is_storage_reference(t) && t->referent == expect) {
        reference_wrap(s, node, false, expect);
        return expect;
    }
    if (node && expect && type_is_storage_reference(expect) && t != expect &&
        t && t->kind != TYPE_NULL) {
        if (t == expect->referent && reference_addressable(node)) {
            reference_wrap(s, node, true, expect);
            return expect;
        }
        sema_error(s, node->token, "reference initialization requires addressable storage of the exact target type");
        return t;
    }
    if (node && expect && !expect->referent && type_is_storage_reference(t))
        t = reference_read(s, node, t);

    /* An integer literal takes the expected integer type when the value fits
       (`byte b = 65`, `uint u = 2`); a value that does not fit is reported. */
    Type *lt = adapt_literal_to(s, node, expect);
    if (lt) return lt;

    if (!node || node->kind != AST_ARRAY_LITERAL) return t;
    if (is_packed_agg(expect)) {
        coerce_packed_literal(s, node, expect);
        return expect;
    }
    if (expect && expect->kind == TYPE_ARRAY) {
        coerce_array_literal(s, node, expect, scope);
        return expect;
    }
    return t;
}

/* `member.member = value` in a table body: an **initializer statement**. It
   runs after the object is built, so it is checked as a statement — not as a
   member declaration, and with no "declared before" restriction (every member
   is set by the time it runs).

   The target must start at a member of the object under construction. That is
   what keeps a table body a *declaration list* rather than a statement list:
   every entry says something about the object being built. `go.pos = ...`
   qualifies; `global.x = 1` and `f().x = 1` do not. */
static void check_initializer(Sema *s, ASTNode *node, Type *owner, Scope *scope) {
    ASTNode *target = node->as.member_assign.target;
    Symbol *m = NULL;
    if (target && target->kind == AST_PATH &&
        array_length(target->as.path.parts) > 0 && owner && owner->members) {
        PathSegment *first = (PathSegment *)array_get(target->as.path.parts, 0);
        m = scope_lookup_local(owner->members, first->name);
    }
    if (!m || m->kind != SYM_MEMBER || m->is_static) {
        sema_error(s, node->token,
                   "an initializer in a table body must start at a member of "
                   "the object under construction");
        return;
    }
    check_member_assign(s, node, scope);
}

static void check_static_initializer(Sema *s, ASTNode *field, Type *owner, Scope *field_scope) {
    Type *declared = field->as.member_assign.declared_type && field->sym ? field->sym->type : NULL;
    Type *vt = check_expr_as(s, field->as.member_assign.value, field_scope, declared);
    if (declared && !assignable(s, declared, vt))
        sema_error(s, field->token, "static initializer does not match its declared type");
    if (!declared && null_inferred(vt))
        sema_error(s, field->token, "cannot infer a static type from 'null'; write 'T ::name = null'");
    record_borrow_escape(s, field->as.member_assign.value, field_scope, true);
    if (!field->type) field->type = vt;
    refine_member(owner, field->as.member_assign.member, vt);
}

static void check_table(Sema *s, ASTNode *table, Type *owner, Scope *scope, bool definition) {
    /* A table's members are visible to each other, so a member function body
       can refer to a sibling member (e.g. `test4` returning `test3`). Expose
       the owner's members on top of the enclosing scope while checking the
       field values, then restore the member scope's parent. */
    Scope *field_scope = scope;
    Scope *saved_parent = NULL;
    Scope *saved_enclosing = s->field_enclosing;
    Type *saved_owner = s->cur_owner;
    Type *saved_access = s->access_owner;
    if (definition) s->access_owner = owner;
    s->cur_owner = owner;
    if (owner && owner->members) {
        saved_parent = owner->members->parent;
        owner->members->parent = scope;
        field_scope = owner->members;
        s->field_enclosing = scope;
    }

    Array *fields = table->as.table.fields;
    for (size_t i = 0; i < array_length(fields); i++) {
        ASTNode *field = *(ASTNode **)array_get(fields, i);
        if (!field) continue;
        if (field->sym && field->sym->is_generic) continue;   /* checked per call */
        if (field->kind == AST_ASSIGN) {
            Type *expect = field->sym ? field->sym->type : NULL;
            Symbol *saved_member = s->default_member;
            s->in_default++;
            s->default_member = field->sym;
            ASTNode *value = field->as.assign.value;
            Type *vt = check_expr_as(s, value, field_scope, expect);
            if (field->sym && field->sym->inherited_from && !field->sym->is_method && !assignable(s, expect, vt))
                sema_error(s, field->token, "inherited field default must match its declared type");
            record_borrow_escape(s, field->as.assign.value, field_scope, true);
            s->in_default--;
            s->default_member = saved_member;
            if (!field->type) field->type = vt;
            /* An inferred member's type comes from this value; `null` cannot
               supply one (a coerced literal's member is already typed). */
            if (null_inferred(vt) && expect &&
                (expect->kind == TYPE_UNKNOWN || expect->kind == TYPE_NULL))
                sema_error(s, field->token,
                           "cannot infer a type from 'null'; write 'Type name = null'");
            refine_member(owner, simple_path_name(field->as.assign.target), vt);
        } else if (field->kind == AST_BIND) {
            /* `Type name = value`: the declared type is the authority. */
            Type *declared = field->sym ? field->sym->type : NULL;
            Symbol *saved_member = s->default_member;
            s->in_default++;
            s->default_member = field->sym;
            ASTNode *value = field->as.bind.value;
            Type *vt = check_expr_as(s, value, field_scope, declared);
            record_borrow_escape(s, field->as.bind.value, field_scope, true);
            s->in_default--;
            s->default_member = saved_member;
            if (declared && !assignable(s, declared, vt)) {
                char want[64], got[64];
                type_str(declared, want, sizeof(want));
                type_str(vt, got, sizeof(got));
                Token at = field->as.bind.value ? field->as.bind.value->token : field->token;
                sema_error(s, at, "cannot bind '%s' to '%s'", got, want);
            }
            if (!field->type) field->type = vt;
        } else if (field->kind == AST_MEMBER_ASSIGN) {
            if (field->as.member_assign.is_static) {
                check_static_initializer(s, field, owner, field_scope);
            } else {
                check_initializer(s, field, owner, field_scope);
            }
        }
    }

    if (owner && owner->members) owner->members->parent = saved_parent;
    s->field_enclosing = saved_enclosing;
    s->cur_owner = saved_owner;
    s->access_owner = saved_access;
}

/* ------------------------------------------------------------------ */
/* Generic instantiation                                              */
/* ------------------------------------------------------------------ */

/* The display name of an instance or an instantiated function: `Box<int>`,
   `Pair<String, int[]>`. */
static const char *instance_display_name(Sema *s, const char *base, Array *args) {
    char buf[192];
    buf[0] = '\0';
    strncat(buf, base ? base : "?", sizeof(buf) - 1);
    strncat(buf, "<", sizeof(buf) - strlen(buf) - 1);
    for (size_t i = 0; i < array_length(args); i++) {
        char ab[64];
        ab[0] = '\0';
        type_str(*(Type **)array_get(args, i), ab, sizeof(ab));
        if (i) strncat(buf, ", ", sizeof(buf) - strlen(buf) - 1);
        strncat(buf, ab, sizeof(buf) - strlen(buf) - 1);
    }
    strncat(buf, ">", sizeof(buf) - strlen(buf) - 1);
    size_t len = strlen(buf);
    char *out = (char *)arena_alloc(s->arena, len + 1);
    if (!out) return base ? base : "?";
    memcpy(out, buf, len + 1);
    return out;
}

/* Check the body of an already-created instance: clone the template's body,
   substitute the parameters, and check it as an ordinary nominal body. */
static void check_instance_body(Sema *s, Type *tmpl, Type *inst) {
    if (!tmpl || !inst || inst->body_state) return;
    collect_type_members(s, inst);
    synchronize_inherited_members(s, inst, 0);
    check_type_body(s, inst);
}

/* Collect bases first, independently of declaration and instantiation order. */
static void collect_type_members(Sema *s, Type *inst) {
    if (!inst || inst->referent || inst->is_template || inst->members_state == 2) return;
    if (inst->members_state == 1) {
        sema_error(s, inst->decl_tok, "cyclic inheritance involving '%s'", inst->name);
        return;
    }
    if (s->inst_depth >= SEMA_MAX_INST_DEPTH) {
        sema_error(s, inst->decl_tok, "inheritance is nested too deeply");
        return;
    }
    Type *tmpl = inst->origin;
    ASTNode *def = tmpl ? tmpl->definition : inst->definition;
    if (!def) return;
    inst->members_state = 1;

    /* Clone the body, then mark the instance as in progress *before* checking
       it: a body that names its own instance (directly or through another
       instantiation) finds this one instead of recursing. */
    ASTNode *body = tmpl ? ast_clone(s->arena, tmpl->inst_body) : def->as.type_def.body;
    inst->inst_body = body;

    /* `T` is the argument, and the template's own name is the instance, so a
       return type can say `-> Box`. */
    Scope *subst = scope_new(s->arena, s->global);
    if (tmpl && tmpl->name) scope_define(s->arena, subst, tmpl->name, inst, SYM_TYPE, false);
    for (size_t i = 0; i < array_length(inst->type_args); i++) {
        const char *pname = *(char **)array_get(tmpl->type_params, i);
        Type *a = *(Type **)array_get(inst->type_args, i);
        scope_define(s->arena, subst, pname, a, SYM_TYPE, false)->type_parameter = true;
    }
    inst->definition_scope = subst;
    inst->src_file = tmpl ? tmpl->src_file : inst->src_file;
    inst->src_source = tmpl ? tmpl->src_source : inst->src_source;

    /* An error inside the body belongs to the template's own source. */
    const char *saved_file = s->diag->file;
    const char *saved_source = s->diag->source;
    if (inst->src_file) diag_set_source(s->diag, inst->src_file, inst->src_source);

    InstFrame frame = { inst->use_tok, inst->use_file, inst->use_source, inst->name };
    s->inst_depth++;
    array_push(s->inst_frames, &frame);
    /* A type's defaults are checked in its declaration context even when its
       first instantiation occurs inside a function. */
    int saved_func_depth = s->func_depth;
    s->func_depth = 0;
    ASTNode *base_node = tmpl ? ast_clone(s->arena, tmpl->super_node) : inst->super_node;
    if (base_node) {
        Type *base = resolve_type_node(s, base_node, subst);
        if (!base || base->kind != TYPE_OBJ || base->referent || base == s->types.object || base->is_template || base->generic_object || (!base->definition && !base->origin)) {
            sema_error(s, base_node->token, "extends requires a nominal heap type");
        } else if (base == inst || base->members_state == 1) {
            sema_error(s, base_node->token, "cyclic inheritance involving '%s'", inst->name);
        } else {
            collect_type_members(s, base);
            inst->super_type = base;
            for (size_t i = 0; i < array_length(base->members->symbols); i++) {
                Symbol *member = *(Symbol **)array_get(base->members->symbols, i);
                if (member->is_static || member->kind == SYM_TYPE) continue;
                Symbol *copy = arena_alloc(s->arena, sizeof *copy);
                *copy = *member;
                copy->next = NULL;
                copy->inherited_from = member;
                copy->overrides = false;
                array_push(inst->members->symbols, &copy);
            }
            if (base->initializers) {
                inst->initializers = arena_array_new(s->arena, sizeof(ASTNode *));
                array_append(inst->initializers, base->initializers->buffer, base->initializers->length);
            }
        }
    }
    Type *saved_owner = s->cur_owner;
    s->cur_owner = inst;
    body->type = inst;
    collect_table_members(s, body, inst, subst);
    s->cur_owner = saved_owner;
    inst->members_state = 2;
    s->func_depth = saved_func_depth;
    array_pop(s->inst_frames, NULL);
    s->inst_depth--;

    diag_set_source(s->diag, saved_file, saved_source);
}

typedef struct { Sema *sema; Symbol *method; unsigned depth; } SignatureNames;

typedef struct { Arena *arena; Array *names, *args; } AliasSignatureArgs;

static void substitute_signature_alias(ASTNode *node, void *ctx) {
    AliasSignatureArgs *subst = ctx;
    if (node->kind == AST_PATH && array_length(node->as.path.parts) == 1) {
        PathSegment *first = array_get(node->as.path.parts, 0);
        for (size_t i = 0; i < array_length(subst->names) && i < array_length(subst->args); i++) {
            if (strcmp(first->name, *(char **)array_get(subst->names, i))) continue;
            *node = *ast_clone(subst->arena, *(ASTNode **)array_get(subst->args, i));
            return;
        }
    }
    ast_for_each_child(node, ctx, substitute_signature_alias);
}

static bool signature_has_unknown(Type *type, unsigned depth) {
    if (!type || depth > SEMA_MAX_INST_DEPTH) return true;
    if (type->referent) return signature_has_unknown(type->referent, depth + 1);
    if (type->kind == TYPE_UNKNOWN) return true;
    if (type->kind == TYPE_ARRAY || type->kind == TYPE_CFUNC) return signature_has_unknown(type->base, depth + 1);
    if (type->kind == TYPE_FUNC) {
        for (size_t i = 0; i < type->param_count; i++)
            if (signature_has_unknown(type->params[i], depth + 1)) return true;
        return signature_has_unknown(type->ret, depth + 1);
    }
    for (size_t i = 0; i < array_length(type->type_args); i++)
        if (signature_has_unknown(*(Type **)array_get(type->type_args, i), depth + 1)) return true;
    return false;
}

static void normalize_signature_names(ASTNode *node, void *ctx);

static void normalize_signature_names_inner(ASTNode *node, void *ctx) {
    SignatureNames *names = ctx;
    if (node->kind == AST_PATH && array_length(node->as.path.parts)) {
        PathSegment *first = array_get(node->as.path.parts, 0);
        Symbol *alias = resolve_path_symbol(node->as.path.parts, array_length(node->as.path.parts), names->sema->global);
        if (alias && alias->is_alias && alias->decl && alias->decl->kind == AST_TYPE_ALIAS) {
            PathSegment *last = array_back(node->as.path.parts);
            ASTNode *expanded = ast_clone(names->sema->arena, alias->decl->as.type_alias.type);
            AliasSignatureArgs subst = {names->sema->arena, alias->decl->as.type_alias.type_params, last->type_args};
            substitute_signature_alias(expanded, &subst);
            *node = *expanded;
            normalize_signature_names(node, ctx);
            return;
        }
        Array *params = names->method->decl->as.func.type_params;
        for (size_t i = 0; i < array_length(params); i++) {
            if (strcmp(first->name, *(char **)array_get(params, i))) continue;
            char key[48]; snprintf(key, sizeof key, "@parameter_%zu", i);
            first->name = arena_strndup(names->sema->arena, key, strlen(key));
            break;
        }
        Type *owner = names->method->declaring_type;
        if (owner && owner->origin) for (size_t i = 0; i < array_length(owner->type_args); i++) {
            if (strcmp(first->name, *(char **)array_get(owner->origin->type_params, i))) continue;
            char key[192]; type_str(*(Type **)array_get(owner->type_args, i), key, sizeof key);
            first->name = arena_strndup(names->sema->arena, key, strlen(key));
            break;
        }
    }
    ast_for_each_child(node, ctx, normalize_signature_names);
}

static void normalize_signature_names(ASTNode *node, void *ctx) {
    SignatureNames *names = ctx;
    if (names->depth >= SEMA_MAX_INST_DEPTH) {
        sema_error(names->sema, node->token, "generic override signature is nested too deeply");
        return;
    }
    names->depth++;
    normalize_signature_names_inner(node, ctx);
    names->depth--;
}

static bool same_generic_signature(Sema *s, Symbol *a, Symbol *b) {
    if (a->decl->has_type_pack != b->decl->has_type_pack) return false;
    if (array_length(a->decl->as.func.type_params) != array_length(b->decl->as.func.type_params)) return false;
    Array *ap = a->decl->as.func.params, *bp = b->decl->as.func.params;
    if (array_length(ap) != array_length(bp)) return false;
    for (size_t i = 1; i <= array_length(ap); i++) {
        Type *av = i == array_length(ap) ? a->type->ret : a->type->params[i];
        Type *bv = i == array_length(bp) ? b->type->ret : b->type->params[i];
        if (av == bv && !signature_has_unknown(av, 0)) continue;
        ASTNode *at = i == array_length(ap) ? a->decl->as.func.ret_type : (*(ASTNode **)array_get(ap, i))->as.param.type;
        ASTNode *bt = i == array_length(bp) ? b->decl->as.func.ret_type : (*(ASTNode **)array_get(bp, i))->as.param.type;
        ASTNode *ac = ast_clone(s->arena, at), *bc = ast_clone(s->arena, bt);
        SignatureNames an = {s, a, 0}, bn = {s, b, 0};
        if (ac) normalize_signature_names(ac, &an);
        if (bc) normalize_signature_names(bc, &bn);
        if (strcmp(ast_dump(s->arena, ac), ast_dump(s->arena, bc))) return false;
    }
    return true;
}

/* External method declarations may occur after a child's declaration. */
static void synchronize_inherited_members(Sema *s, Type *type, unsigned depth) {
    if (!type || type->referent || type->is_template || depth >= SEMA_MAX_INST_DEPTH) return;
    Type *base = type->super_type;
    if (base) {
        synchronize_inherited_members(s, base, depth + 1);
        for (size_t i = 0; i < array_length(base->members->symbols); i++) {
            Symbol *b = *(Symbol **)array_get(base->members->symbols, i);
            if (b->is_static || b->kind == SYM_TYPE || b->generic_template) continue;
            Symbol *found = NULL;
            for (size_t j = 0; j < array_length(type->members->symbols); j++) {
                Symbol *m = *(Symbol **)array_get(type->members->symbols, j);
                if (strcmp(m->name, b->name)) continue;
                bool same = m->is_method == b->is_method;
                if (same && m->is_method) {
                    same = m->type->param_count == b->type->param_count;
                    for (size_t p = 1; same && p < m->type->param_count; p++)
                        if (m->type->params[p] != b->type->params[p]) same = false;
                }
                if (same) { found = m; break; }
            }
            if (!found) {
                Symbol *copy = arena_alloc(s->arena, sizeof *copy);
                *copy = *b;
                copy->next = NULL;
                copy->inherited_from = b;
                copy->overrides = false;
                array_push(type->members->symbols, &copy);
            } else if (found->declaring_type == type && found->is_method) {
                if (!found->overrides) sema_error(s, found->decl_tok, "inherited method '%s' requires 'override'", found->name);
                if (!symbol_accessible(b, type)) sema_error(s, found->decl_tok, "cannot override private method '%s'", found->name);
                if (found->type->ret != b->type->ret || found->is_private != b->is_private || found->is_generic != b->is_generic)
                    sema_error(s, found->decl_tok, "override signature and visibility must match the base method");
                if (found->is_generic && b->is_generic && !same_generic_signature(s, found, b))
                    sema_error(s, found->decl_tok, "generic override signature must match the base method");
                for (size_t p = 1; p < found->type->param_count; p++)
                    if (type_param_moves(found->type, p) != type_param_moves(b->type, p))
                        sema_error(s, found->decl_tok, "override move modes must match the base method");
                found->inherited_from = b;
                found->method_family = b->method_family;
            }
        }
    }
    for (size_t i = 0; i < array_length(type->members->symbols); i++) {
        Symbol *m = *(Symbol **)array_get(type->members->symbols, i);
        if (m->overrides && !m->inherited_from)
            sema_error(s, m->decl_tok, "no inherited method matches override '%s'", m->name);
    }
}

static void check_type_body(Sema *s, Type *type) {
    if (!type || type->body_state || type->is_template || !type->inst_body) return;
    type->body_state = 1;
    if (type->super_type) check_type_body(s, type->super_type);
    for (size_t i = 0; i < array_length(type->members->symbols); i++) {
        Symbol *m = *(Symbol **)array_get(type->members->symbols, i);
        if (m->inherited_from && !m->overrides) m->type = m->inherited_from->type;
    }
    const char *file = s->diag->file, *source = s->diag->source;
    int saved_depth = s->func_depth;
    s->func_depth = 0;
    if (type->origin) {
        InstFrame frame = {type->use_tok, type->use_file, type->use_source, type->name};
        array_push(s->inst_frames, &frame);
        s->inst_depth++;
    }
    if (type->src_file) diag_set_source(s->diag, type->src_file, type->src_source);
    check_table(s, type->inst_body, type, type->definition_scope, true);
    if (type->origin) {
        array_pop(s->inst_frames, NULL);
        s->inst_depth--;
    }
    s->func_depth = saved_depth;
    diag_set_source(s->diag, file, source);
    type->body_state = 2;
}

/* Instances created while definitions were still being registered get their
   body checked here, once every unit's types, globals and functions exist. */
static void check_pending_instances(Sema *s) {
    for (size_t i = 0; i < array_length(s->pending_insts); i++) {
        Type *inst = *(Type **)array_get(s->pending_insts, i);
        if (!inst || !inst->origin) continue;
        check_instance_body(s, inst->origin, inst);
    }
}

/* The instance of `tmpl` for `args`, checking its body on first use. Instances
   are interned, so one argument list is one type — which object identity
   (`assignable`'s `target == value`) needs. */
static Type *instantiate_template(Sema *s, Type *tmpl, Array *args, Token at) {
    Type *existing = type_instance_find(&s->types, tmpl, args);
    if (existing) return existing;

    const char *name = instance_display_name(s, tmpl->name, args);
    if (s->inst_depth >= SEMA_MAX_INST_DEPTH) {
        sema_error(s, at, "'%s' is nested too deeply to instantiate", name);
        return s->types.unknown;
    }

    Type *inst = type_instance(&s->types, tmpl, args, name);
    if (!inst) return s->types.unknown;
    /* Remember where it was created: the body check may be deferred, long
       after the use site's source has been swapped out. */
    inst->use_tok = at;
    inst->use_file = s->diag->file;
    inst->use_source = s->diag->source;

    /* While definitions are still being registered the body has to wait: it
       may name a global declared later in the program. */
    if (s->defer_inst) {
        array_push(s->pending_insts, &inst);
        collect_type_members(s, inst);
        return inst;
    }
    check_instance_body(s, tmpl, inst);
    return inst;
}

/* Resolve a written `<...>` list into types: the arity must match `want`, and
   every entry must name a type. Returns NULL (after reporting) on a problem. */
static Array *resolve_type_arg_list(Sema *s, const char *what, Array *param_names,
                                    size_t want, bool has_pack, Array *written, Scope *scope, Token at) {
    size_t got = array_length(written);
    Array *resolved = arena_array_new(s->arena, sizeof(Type *));
    for (size_t i = 0; i < got; i++) {
        ASTNode *arg = *(ASTNode **)array_get(written, i);
        if (arg->kind == AST_PACK_EXPANSION) {
            Type *pack = resolve_pack(s, arg, scope);
            if (!pack) return NULL;
            for (size_t j = 0; j < pack->param_count; j++) array_push(resolved, &pack->params[j]);
            continue;
        }
        /* An argument written as a bare name must name a type: `Box<int>` is
           fine, `Box<n>` for a value is a mistake worth naming. */
        if (arg && arg->kind == AST_PATH && array_length(arg->as.path.parts) == 1) {
            PathSegment *seg0 = (PathSegment *)array_get(arg->as.path.parts, 0);
            if (!seg0->type_args) {
                /* A type argument names a type, so a type wins over a value of
                   the same name (the enclosing method's receiver). */
                Symbol *asym = lookup_type_name(scope, seg0->name);
                if (!asym) {
                    const char *pname = (param_names && i < array_length(param_names))
                                            ? *(char **)array_get(param_names, i)
                                            : "T";
                    sema_error(s, arg->token, "'%s' is not a type; '%s' expects '%s'",
                               seg0->name, what, pname);
                    return NULL;
                }
            }
        }
        Type *at = resolve_type_node(s, arg, scope);
        if (!at || at->kind == TYPE_UNKNOWN) return NULL;
        array_push(resolved, &at);
    }
    got = array_length(resolved);
    if (has_pack ? got + 1 < want : got != want) {
        sema_error(s, at, "'%s' expects %s%zu type argument%s, got %zu", what,
                   has_pack ? "at least " : "", has_pack ? want - 1 : want,
                   want == 1 ? "" : "s", got);
        return NULL;
    }
    if (has_pack) {
        Type *pack = type_pack(&s->types, got > want - 1 ? (Type **)resolved->buffer + want - 1 : NULL, got - (want - 1));
        while (array_length(resolved) > want - 1) array_pop(resolved, NULL);
        array_push(resolved, &pack);
    }
    return resolved;
}

/* The function type a generic alias names for these arguments: the aliased
   function type is resolved with the parameters bound (`type_func` interns the
   result, so every use of one argument list is one `Type*`). */
static Type *instantiate_alias(Sema *s, Symbol *sym, Array *args, Token at) {
    ASTNode *alias = sym ? sym->decl : NULL;
    if (!alias || alias->kind != AST_TYPE_ALIAS) return s->types.unknown;
    if (s->inst_depth >= SEMA_MAX_INST_DEPTH) {
        sema_error(s, at, "'%s' is nested too deeply to instantiate", sym->name);
        return s->types.unknown;
    }
    Array *names = sym->type ? sym->type->type_params : NULL;
    Scope *subst = scope_new(s->arena, s->global);
    bind_type_parameters(s, subst, names, args, alias->has_type_pack);
    s->inst_depth++;
    Type *t = resolve_type_node(s, alias->as.type_alias.type, subst);
    s->inst_depth--;
    if (!t || t->kind == TYPE_UNKNOWN) return s->types.unknown;
    return t;
}

/* `Name<...>`: the instance `sym` names for these arguments. */
static Type *resolve_type_args(Sema *s, Symbol *sym, Array *args, Scope *scope, Token at) {
    /* Only a type symbol may carry type arguments. */
    bool is_type = sym && sym->kind == SYM_TYPE;
    if (!is_type) {
        sema_error(s, at, "type arguments on '%s', which is not a type",
                   sym ? sym->name : "?");
        return s->types.unknown;
    }
    /* A function-type alias: bind the written arguments to its parameters and
       resolve the aliased function type (`plans/done/function_type_aliases.md`). A
       non-generic alias has no parameters, so arguments here are an arity error. */
    if (sym->is_alias) {
        Array *names = sym->type ? sym->type->type_params : NULL;
        Array *resolved = resolve_type_arg_list(s, sym->name, names,
                                                array_length(names), sym->decl->has_type_pack, args, scope, at);
        if (!resolved) return s->types.unknown;
        return instantiate_alias(s, sym, resolved, at);
    }
    Type *tmpl = sym->type;
    /* Inside an instance's own body the template's name denotes the instance,
       so `Box<T[]>` written there has to reach the template behind it. */
    if (tmpl && tmpl->origin) tmpl = tmpl->origin;
    if (!tmpl || !tmpl->is_template) {
        sema_error(s, at, "'%s' is not a generic type", sym->name);
        return s->types.unknown;
    }
    Array *resolved = resolve_type_arg_list(s, sym->name, tmpl->type_params,
                                            array_length(tmpl->type_params), tmpl->has_type_pack, args, scope, at);
    if (!resolved) return s->types.unknown;
    return instantiate_template(s, tmpl, resolved, at);
}

/* The type a path segment denotes: arguments instantiate, and a template
   written without them is an error up front rather than a confusion later. */
static Type *segment_type(Sema *s, Symbol *sym, PathSegment *seg, Scope *scope, Token at) {
    if (!(s->in_callee && sym && sym->type && sym->type->kind == TYPE_FUNC))
        check_access(s, sym, seg && seg->tok.length ? seg->tok : at);
    if (seg && seg->type_args && !(sym && sym->is_generic && sym->is_method && !s->in_callee))
        return resolve_type_args(s, sym, seg->type_args, scope, at);
    Type *t = sym ? sym->type : NULL;
    if (t && t->kind == TYPE_FUNC && t->c_variadic && !s->in_callee)
        sema_error(s, at, "C variadic declarations must be called directly; use a named Oby wrapper for a function value");
    if (t && t->is_template) {
        sema_error(s, at, "'%s' expects type arguments ('%s<...>')", sym->name, sym->name);
        return s->types.unknown;
    }
    return t;
}

/* ------------------------------------------------------------------ */
/* Generic functions                                                  */
/* ------------------------------------------------------------------ */

/* The index of a generic function's parameter among its names, or -1. */
static int type_param_index(Array *names, const char *name) {
    for (size_t i = 0; i < array_length(names); i++) {
        const char *pn = *(char **)array_get(names, i);
        if (pn && strcmp(pn, name) == 0) return (int)i;
    }
    return -1;
}

/* Bind a generic function's type parameters by matching one declared parameter
   type against the type of the argument written for it. */
static bool unify_param(Sema *s, Array *names, Type **binds, ASTNode *decl,
                        Type *actual, Scope *scope, Token at);

static bool unify_type_sequence(Sema *s, Array *names, Type **binds, Array *decls,
                                 Type *const *actual, size_t count, Scope *scope, Token at) {
    size_t n = array_length(decls), expansions = 0;
    int pack_index = -1;
    for (size_t i = 0; i < n; i++) {
        ASTNode *decl = *(ASTNode **)array_get(decls, i);
        if (decl->kind != AST_PACK_EXPANSION) continue;
        while (decl->kind == AST_PACK_EXPANSION) decl = decl->as.unary.operand;
        int index = decl->kind == AST_PATH && array_length(decl->as.path.parts) == 1
            ? type_param_index(names, ((PathSegment *)array_get(decl->as.path.parts, 0))->name) : -1;
        if (index < 0) {
            sema_error(s, decl->token, "a type expansion requires a declared type parameter pack");
            return false;
        }
        if (pack_index >= 0 && pack_index != index) {
            sema_error(s, at, "cannot infer multiple independent type packs in one type list");
            return false;
        }
        pack_index = index;
        expansions++;
    }
    size_t fixed = n - expansions;
    if (expansions ? count < fixed : count != n) {
        sema_error(s, at, "expected %s%zu parameter%s, got %zu",
                   expansions ? "at least " : "", fixed, fixed == 1 ? "" : "s", count);
        return false;
    }
    if (expansions && (count - fixed) % expansions) {
        sema_error(s, at, "argument count does not match the repeated type pack expansions");
        return false;
    }
    size_t length = expansions ? (count - fixed) / expansions : 0, cursor = 0;
    for (size_t i = 0; i < n; i++) {
        ASTNode *decl = *(ASTNode **)array_get(decls, i);
        if (decl->kind == AST_PACK_EXPANSION) {
            Type *pack = type_pack(&s->types, length ? actual + cursor : NULL, length);
            while (decl->kind == AST_PACK_EXPANSION) decl = decl->as.unary.operand;
            if (!unify_param(s, names, binds, decl, pack, scope, at)) return false;
            cursor += length;
        } else {
            if (!unify_param(s, names, binds, decl, actual[cursor++], scope, at)) return false;
        }
    }
    return true;
}

static bool unify_param(Sema *s, Array *names, Type **binds, ASTNode *decl,
                        Type *actual, Scope *scope, Token at) {
    if (!decl || !actual) return true;
    if (decl->kind == AST_PATH) {
        PathSegment *first = (PathSegment *)array_get(decl->as.path.parts, 0);
        int idx = type_param_index(names, first->name);
        if (idx >= 0) {
            if (array_length(decl->as.path.parts) != 1) {
                sema_error(s, at, "type parameter '%s' cannot have members", first->name);
                return false;
            }
            if (binds[idx]) {
                if (binds[idx] != actual) {
                    char a[64], b[64];
                    type_str(binds[idx], a, sizeof(a));
                    type_str(actual, b, sizeof(b));
                    sema_error(s, at, "'%s' cannot be both '%s' and '%s'", first->name, a, b);
                    return false;
                }
                return true;
            }
            binds[idx] = actual;
            return true;
        }
        if (!strcmp(first->name, "cfunc") && first->type_args) {
            if (actual->kind != TYPE_CFUNC || array_length(first->type_args) != 1) {
                sema_error(s, at, "expected a matching cfunc<T> pointer"); return false;
            }
            return unify_param(s, names, binds, *(ASTNode **)array_get(first->type_args, 0), actual->base, scope, at);
        }
        /* A generic type name: the argument must be one of its instances, whose
           own arguments bind this function's parameters (`Box<T>` against
           `Box<int>`). */
        if (first->type_args) {
            Symbol *gsym = resolve_path_symbol(decl->as.path.parts, array_length(decl->as.path.parts), scope);
            if (gsym && gsym->is_alias && gsym->decl && gsym->decl->kind == AST_TYPE_ALIAS) {
                if (s->inst_depth >= SEMA_MAX_INST_DEPTH) {
                    sema_error(s, at, "alias '%s' is nested too deeply to infer", gsym->name);
                    return false;
                }
                Array *alias_names = gsym->decl->as.type_alias.type_params;
                size_t length = array_length(alias_names);
                Type **alias_binds = arena_alloc(s->arena, (length ? length : 1) * sizeof *alias_binds);
                memset(alias_binds, 0, length * sizeof *alias_binds);
                s->inst_depth++;
                bool ok = unify_param(s, alias_names, alias_binds, gsym->decl->as.type_alias.type, actual, scope, at);
                s->inst_depth--;
                if (!ok) return false;
                Array *flat = arena_array_new(s->arena, sizeof(Type *));
                for (size_t i = 0; i < length; i++) {
                    Type *type = alias_binds[i];
                    if (!type) {
                        sema_error(s, at, "cannot infer type parameter '%s' for alias '%s'",
                                   *(char **)array_get(alias_names, i), gsym->name);
                        return false;
                    }
                    if (type->is_type_pack)
                        for (size_t j = 0; j < type->param_count; j++) array_push(flat, &type->params[j]);
                    else array_push(flat, &type);
                }
                PathSegment *last = array_back(decl->as.path.parts);
                return unify_type_sequence(s, names, binds, last->type_args, flat->buffer,
                                           array_length(flat), scope, at);
            }
            Type *gtmpl = (gsym && gsym->kind == SYM_TYPE) ? gsym->type : NULL;
            if (gtmpl && gtmpl->is_template) {
                if (!actual->origin || actual->origin != gtmpl) {
                    char got[64];
                    type_str(actual, got, sizeof(got));
                    sema_error(s, at, "expected '%s<...>', got '%s'", first->name, got);
                    return false;
                }
                Array *flat = arena_array_new(s->arena, sizeof(Type *));
                for (size_t i = 0; i < array_length(actual->type_args); i++) {
                    Type *type = *(Type **)array_get(actual->type_args, i);
                    if (type->is_type_pack)
                        for (size_t j = 0; j < type->param_count; j++) array_push(flat, &type->params[j]);
                    else array_push(flat, &type);
                }
                return unify_type_sequence(s, names, binds, first->type_args, flat->buffer, array_length(flat), scope, at);
            }
        }
        /* Any other type: the argument has to fit it. */
        Type *want = resolve_type_node(s, decl, scope);
        if (want && want->kind != TYPE_UNKNOWN && !assignable(s, want, actual)) {
            char a[64], b[64];
            type_str(want, a, sizeof(a));
            type_str(actual, b, sizeof(b));
            sema_error(s, at, "expected '%s', got '%s'", a, b);
            return false;
        }
        return true;
    }
    if (decl->kind == AST_ARRAY_TYPE) {
        if (actual->kind != TYPE_ARRAY) {
            char got[64];
            type_str(actual, got, sizeof(got));
            sema_error(s, at, "expected an array, got '%s'", got);
            return false;
        }
        if (decl->as.array_type.has_length && actual->size != decl->as.array_type.length) {
            sema_error(s, at, "expected %zu elements, got %zu", decl->as.array_type.length,
                       actual->size);
            return false;
        }
        return unify_param(s, names, binds, decl->as.array_type.element, actual->base, scope, at);
    }
    if (decl->kind == AST_FUNC_TYPE) {
        if (actual->kind != TYPE_FUNC) {
            char got[64];
            type_str(actual, got, sizeof(got));
            sema_error(s, at, "expected a function, got '%s'", got);
            return false;
        }
        if (!unify_type_sequence(s, names, binds, decl->as.func_type.params,
                                 actual->params, actual->param_count, scope, at)) return false;
        if (decl->as.func_type.ret)
            return unify_param(s, names, binds, decl->as.func_type.ret, actual->ret, scope, at);
        return true;
    }
    return true;
}

/* The instantiation of the generic function `tmpl` for `args`: a clone of its
   body checked with the parameters bound, living in a global of its own. */
static void expand_function_parameters(Sema *s, ASTNode *function, Scope *scope) {
    Array *original = function->as.func.params;
    Array *expanded = arena_array_new(s->arena, sizeof(ASTNode *));
    for (size_t i = 0; i < array_length(original); i++) {
        ASTNode *param = *(ASTNode **)array_get(original, i);
        if (!param->as.param.type || param->as.param.type->kind != AST_PACK_EXPANSION) {
            array_push(expanded, &param);
            continue;
        }
        Type *types = resolve_pack(s, param->as.param.type, scope);
        if (!types) continue;
        function->sema.pack_name = param->as.param.name;
        function->sema.pack_params = arena_array_new(s->arena, sizeof(ASTNode *));
        for (size_t j = 0; j < types->param_count; j++) {
            ASTNode *item = ast_clone(s->arena, param);
            char name[64]; snprintf(name, sizeof name, "@pack_parameter_%zu", j);
            item->as.param.name = arena_strndup(s->arena, name, strlen(name));
            snprintf(name, sizeof name, "@pack_type_%zu", j);
            char *type_name = arena_strndup(s->arena, name, strlen(name));
            scope_define(s->arena, scope, type_name, types->params[j], SYM_TYPE, false);
            ASTNode *type = ast_node_new(s->arena, AST_PATH, param->token);
            type->as.path.parts = arena_array_new(s->arena, sizeof(PathSegment));
            PathSegment part = {type_name, false, NULL, param->token};
            array_push(type->as.path.parts, &part);
            item->as.param.type = type;
            array_push(expanded, &item);
            array_push(function->sema.pack_params, &item);
        }
    }
    function->as.func.params = expanded;
}

static Symbol *instantiate_func(Sema *s, Symbol *tmpl, Array *args, Type *owner_inst, Token at) {
    ASTNode *decl = tmpl->decl;
    if (!decl) return NULL;
    if (decl->sema.insts) {
        for (size_t i = 0; i < array_length(decl->sema.insts); i++) {
            ASTNode *clone = *(ASTNode **)array_get(decl->sema.insts, i);
            if (!clone || !clone->sema.type_args) continue;
            if (array_length(clone->sema.type_args) != array_length(args)) continue;
            bool same = true;
            for (size_t j = 0; j < array_length(args); j++) {
                Type *a = *(Type **)array_get(clone->sema.type_args, j);
                Type *b = *(Type **)array_get(args, j);
                if (a != b) { same = false; break; }
            }
            if (same) return clone->sym;
        }
    } else {
        decl->sema.insts = arena_array_new(s->arena, sizeof(ASTNode *));
    }

    const char *name = instance_display_name(s, tmpl->name, args);
    /* Display strings are bounded; distinct long packs must still get distinct
       private callable identities. Exact instances were interned above. */
    if (scope_lookup_local(s->global, name)) {
        char suffix[48]; snprintf(suffix, sizeof suffix, "@%zu", array_length(decl->sema.insts));
        size_t length = strlen(name) + strlen(suffix) + 1;
        char *unique = arena_alloc(s->arena, length);
        snprintf(unique, length, "%s%s", name, suffix);
        name = unique;
    }
    if (s->inst_depth >= SEMA_MAX_INST_DEPTH) {
        sema_error(s, at, "'%s' is nested too deeply to instantiate", name);
        return NULL;
    }

    ASTNode *clone = ast_clone(s->arena, decl);
    if (!clone) return NULL;
    clone->sema.type_args = args;
    clone->sema.is_method = tmpl->is_method;

    /* Each instantiation owns a global: codegen stores its function value there
       (`gen_func_insts`). */
    Symbol *sym = scope_define(s->arena, s->global, name, NULL, SYM_FUNC, false);
    if (!sym) return NULL;
    sym->is_global = true;
    sym->decl_tok = decl->token;
    sym->decl = clone;
    sym->init = clone;
    sym->is_method = tmpl->is_method;
    clone->sym = sym;
    array_push(decl->sema.insts, &clone);

    Scope *subst = scope_new(s->arena, s->global);
    /* A method's body also needs the enclosing type's bindings, exactly as the
       type's own instantiation provided them. */
    if (owner_inst && owner_inst->origin) {
        Type *otmpl = owner_inst->origin;
        if (otmpl->name) scope_define(s->arena, subst, otmpl->name, owner_inst, SYM_TYPE, false);
        for (size_t i = 0; i < array_length(owner_inst->type_args); i++) {
            const char *pn = *(char **)array_get(otmpl->type_params, i);
            Type *a = *(Type **)array_get(owner_inst->type_args, i);
            scope_define(s->arena, subst, pn, a, SYM_TYPE, false)->type_parameter = true;
        }
    }
    Array *names = decl->as.func.type_params;
    bind_type_parameters(s, subst, names, args, decl->has_type_pack);
    expand_function_parameters(s, clone, subst);

    /* The instantiation belongs to the unit that declared the template: its
       signature and body are checked against that unit's view of the scope,
       and an error in the body points into the template's own file, not the
       call site. */
    const char *saved_file = s->diag->file;
    const char *saved_source = s->diag->source;
    ProgramUnit *decl_unit = unit_for_file(s, tmpl->decl_file);
    if (decl_unit) diag_set_source(s->diag, decl_unit->file, decl_unit->source);

    /* The signature comes first: a call inside the body (recursion) needs it.
       A parameter error was reported at the declaration, so the clone stays
       quiet. */
    clone->type = func_type_from_params(s, clone->as.func.params,
                                        clone->as.func.ret_type,
                                        subst, false);
    sym->type = clone->type;

    /* Keep the enclosing type available while checking a method instance. */
    Type *saved_owner = s->cur_owner;
    if (owner_inst) s->cur_owner = owner_inst;
    /* `saved_file`/`saved_source` are the use site's: a body error is reported
       there, with the body as a note. */
    InstFrame frame = { at, saved_file, saved_source, name };
    s->inst_depth++;
    array_push(s->inst_frames, &frame);
    check_func_body(s, clone, subst);
    array_pop(s->inst_frames, NULL);
    s->inst_depth--;
    s->cur_owner = saved_owner;
    diag_set_source(s->diag, saved_file, saved_source);

    return sym;
}

static void register_virtual_method(Sema *s, Symbol *tmpl, Symbol *result, Array *args, Token at) {
    if (!result || !tmpl->is_method || !tmpl->declaring_type || tmpl->declaring_type->kind != TYPE_OBJ) return;
    Symbol *root = tmpl->method_family ? tmpl->method_family : tmpl;
    if (!root->virtual_instances) root->virtual_instances = arena_array_new(s->arena, sizeof(Symbol *));
    Symbol *slot = NULL;
    for (size_t i = 0; i < array_length(root->virtual_instances); i++) {
        Symbol *v = *(Symbol **)array_get(root->virtual_instances, i);
        bool same = array_length(v->method_args) == array_length(args);
        for (size_t j = 0; same && j < array_length(args); j++)
            if (*(Type **)array_get(v->method_args, j) != *(Type **)array_get(args, j)) same = false;
        if (same) { slot = v; break; }
    }
    if (!slot) {
        char key[64];
        snprintf(key, sizeof key, "@virtual_%zu", array_length(root->declaring_type->members->symbols));
        slot = scope_define(s->arena, root->declaring_type->members, arena_strndup(s->arena, key, strlen(key)),
                            result->type, SYM_MEMBER, false);
        slot->method_args = args;
        slot->generic_template = root;
        slot->declaring_type = root->declaring_type;
        slot->method_family = slot;
        slot->is_method = true;
        slot->decl_tok = at;
        array_push(root->virtual_instances, &slot);
    }
    result->virtual_slot = slot;
}

/* A call of a generic function: the type arguments are written (`f<int>(...)`)
   or inferred from the call's own arguments. Returns the instantiation. */
static Symbol *resolve_generic_call(Sema *s, Symbol *tmpl, Array *written_args,
                                    Type **arg_types, size_t argc,
                                    Scope *scope, Token at, Type *owner_inst) {
    check_access(s, tmpl, at);
    Array *names = tmpl->decl ? tmpl->decl->as.func.type_params : NULL;
    size_t want = array_length(names);
    Array *targs = NULL;
    size_t skip = owner_inst ? 1 : 0;
    Array *dparams = tmpl->decl ? tmpl->decl->as.func.params : NULL;
    size_t nparams = array_length(dparams);
    if (!params_accept(dparams, argc + skip)) {
        bool pack = parameter_pack_index(dparams) < nparams;
        size_t minimum = nparams - skip - (pack ? 1 : 0);
        sema_error(s, at, "'%s' expects %s%zu argument%s, got %zu", tmpl->name,
                   pack ? "at least " : "", minimum, minimum == 1 ? "" : "s", argc);
        return NULL;
    }
    if (written_args) {
        targs = resolve_type_arg_list(s, tmpl->name, names, want, tmpl->decl->has_type_pack, written_args, scope, at);
        if (!targs) return NULL;
    } else {
        /* A method's first declared parameter is its receiver. Declared types
           resolve where the declaration lives: for a method, the enclosing
           type's bindings (so `T` means the receiver's argument). */
        Scope *decl_scope = s->global;
        if (owner_inst && owner_inst->origin) {
            Type *otmpl = owner_inst->origin;
            decl_scope = scope_new(s->arena, s->global);
            if (otmpl->name)
                scope_define(s->arena, decl_scope, otmpl->name, owner_inst, SYM_TYPE, false);
            for (size_t i = 0; i < array_length(owner_inst->type_args); i++)
                scope_define(s->arena, decl_scope,
                             *(char **)array_get(otmpl->type_params, i),
                             *(Type **)array_get(owner_inst->type_args, i), SYM_TYPE, false);
        }
        Type **binds = (Type **)arena_alloc(s->arena, sizeof(Type *) * (want ? want : 1));
        for (size_t i = 0; i < want; i++) binds[i] = NULL;
        if (parameter_pack_index(dparams) < nparams) {
            Array *types = arena_array_new(s->arena, sizeof(ASTNode *));
            for (size_t i = skip; i < nparams; i++) {
                ASTNode *p = *(ASTNode **)array_get(dparams, i);
                array_push(types, &p->as.param.type);
            }
            if (!unify_type_sequence(s, names, binds, types, arg_types, argc, decl_scope, at)) return NULL;
        } else {
            for (size_t i = skip; i < argc + skip; i++) {
                ASTNode *p = *(ASTNode **)array_get(dparams, i);
                if (!unify_param(s, names, binds, p ? p->as.param.type : NULL, arg_types[i - skip],
                                 decl_scope, p ? p->token : at)) return NULL;
            }
        }
        targs = arena_array_new(s->arena, sizeof(Type *));
        for (size_t i = 0; i < want; i++) {
            if (!binds[i]) {
                sema_error(s, at,
                           "cannot infer type parameter '%s' for '%s'; name it: "
                           "'%s<...>(...)'",
                           *(char **)array_get(names, i), tmpl->name, tmpl->name);
                return NULL;
            }
            array_push(targs, &binds[i]);
        }
    }
    Type *saved_access = s->access_owner;
    s->access_owner = tmpl->declaring_type;
    Symbol *result = instantiate_func(s, tmpl, targs, owner_inst, at);
    register_virtual_method(s, tmpl, result, targs, at);
    s->access_owner = saved_access;
    return result;
}

/* Close generic dispatch over all reachable concrete types before layout. */
static void complete_virtual_methods(Sema *s) {
    size_t previous = SIZE_MAX;
    for (unsigned round = 0; round < SEMA_MAX_INST_DEPTH && !s->had_error; round++) {
        size_t count = array_length(s->types.all) + array_length(s->global->symbols);
        for (size_t i = 0; i < array_length(s->types.all); i++) {
            Type *type = *(Type **)array_get(s->types.all, i);
            if (!type->referent && type->members) count += array_length(type->members->symbols);
        }
        if (count == previous) return;
        previous = count;
        for (size_t i = 0; i < array_length(s->types.all); i++) {
            Type *type = *(Type **)array_get(s->types.all, i);
            if (type->referent || type->is_template || type->kind != TYPE_OBJ) continue;
            for (size_t j = 0; j < array_length(type->members->symbols); j++) {
                Symbol *method = *(Symbol **)array_get(type->members->symbols, j);
                if (!method->is_generic || !method->is_method) continue;
                Symbol *root = method->method_family ? method->method_family : method;
                for (size_t k = 0; k < array_length(root->virtual_instances); k++) {
                    Symbol *slot = *(Symbol **)array_get(root->virtual_instances, k);
                    Type *saved_access = s->access_owner;
                    s->access_owner = method->declaring_type;
                    Symbol *impl = instantiate_func(s, method, slot->method_args, method->declaring_type, slot->decl_tok);
                    s->access_owner = saved_access;
                    if (!impl) continue;
                    impl->virtual_slot = slot;
                    Symbol *own_slot = scope_lookup_local(type->members, slot->name);
                    if (!own_slot) {
                        own_slot = scope_define(s->arena, type->members, slot->name, impl->type, SYM_MEMBER, false);
                        own_slot->is_method = true;
                        own_slot->method_family = slot;
                        own_slot->generic_template = root;
                        own_slot->inherited_from = slot;
                    }
                    own_slot->init = impl->decl;
                    own_slot->decl = impl->decl;
                    own_slot->type = impl->type;
                    if (type == root->declaring_type) slot->init = impl->decl;
                    Type *signature = slot->type;
                    if (signature->ret != impl->type->ret || signature->param_count != impl->type->param_count) {
                        sema_error(s, slot->decl_tok, "generic override signature must match the base specialization");
                    } else for (size_t p = 1; p < signature->param_count; p++)
                        if (signature->params[p] != impl->type->params[p] || type_param_moves(signature, p) != type_param_moves(impl->type, p))
                            sema_error(s, slot->decl_tok, "generic override signature must match the base specialization");
                }
            }
        }
    }
    if (!s->had_error) sema_error(s, (Token){0}, "generic virtual specialization is nested too deeply");
}

/* Type-check an array growth method (`arr.push(x)`, `.pop()`, `.insert(i, x)`,
   `.remove(i)`). These are compiler intrinsics, not real functions. Returns
   true (and fills in the call node) when the syntax applies to an array. */
/* Intrinsic operations on arrays of inline values do not publish references. */
static void borrow_inline_array(ASTNode *receiver, Scope *scope) {
    const char *name = simple_path_name(receiver);
    if (!name || receiver->as.path.is_global) return;
    Symbol *sym = scope_lookup(scope, name);
    if (sym && sym->type && sym->type->kind == TYPE_ARRAY &&
        sym->type->base && !type_is_tagged(sym->type->base))
        receiver->sema.owned_read = true;
}

static void borrow_array_field(Sema *s, ASTNode *receiver, Scope *scope) {
    if (receiver->kind != AST_PATH || array_length(receiver->as.path.parts) != 2) return;
    PathSegment *base = array_get(receiver->as.path.parts, 0);
    PathSegment *name = array_get(receiver->as.path.parts, 1);
    Symbol *root = receiver->as.path.is_global ? scope_lookup_local(s->global, base->name) :
                                                scope_lookup(scope, base->name);
    if (!root || !root->type || !root->type->members || name->is_static ||
        base->type_args || name->type_args) return;
    Symbol *field = scope_lookup_local(root->type->members, name->name);
    if (field && !field->is_static && field->type && field->type->kind == TYPE_ARRAY)
        receiver->sema.owned_read = true;
}

static Symbol *mark_slot_mutation(Sema *s, ASTNode *recv, Scope *scope, TypeKind kind) {
    const char *name = simple_path_name(recv);
    Symbol *sym = name && !recv->as.path.is_global ? scope_lookup(scope, name) : NULL;
    if (!sym || !sym->type || sym->type->kind != kind) return NULL;
    /* A method writing through `self` mutates the caller's object: the write
       is tracked against the receiver itself (the object outlives the call). */
    if (sym->is_receiver) {
        recv->sema.owned_read = true;
        return sym;
    }
    if (!sym->is_owned) return NULL;
    if (sym->is_global ? scope != s->global || !sym->type->generic_object
                       : sym->def_func != s->cur_func) return NULL;
    recv->sema.owned_read = true;
    return sym->ownership_root;
}

static bool shared_slot_value(const ASTNode *value) {
    return value && (value->kind == AST_STRING_LITERAL || value->kind == AST_NULL ||
        (value->kind == AST_PATH && value->sym && value->sym->kind == SYM_FUNC &&
         value->sym->is_global && value->sym->native_id < 0 &&
         !value->sym->function_reassigned && value->sym->decl &&
         value->sym->decl->kind == AST_ASSIGN));
}



/* An owning field is stable for the life of its receiver. Restrict inference
   to an empty array default. Whole-field overrides are checked after typing. */
static bool empty_array_field(const Symbol *field) {
    ASTNode *init = field->init;
    return field->kind == SYM_MEMBER && !field->is_static && init &&
           field->type && field->type->kind == TYPE_ARRAY &&
           init->kind == AST_ARRAY_LITERAL && !init->as.array.repeat &&
           !array_length(init->as.array.elements);
}

/* A field that can own its array storage: its identity is created by the
   first store — an empty `[]` default, a `null` default, a fresh literal, or
   no default at all — and is stable afterwards. */
static bool storable_array_field(Symbol *field) {
    return field->kind == SYM_MEMBER && !field->is_static &&
           field->type && field->type->kind == TYPE_ARRAY &&
           (!field->init || field->init->kind == AST_ARRAY_LITERAL ||
            field->init->kind == AST_NULL);
}

static Symbol *receiver_array_field(Sema *s, ASTNode *array) {
    Array *path = array->sema.syms;
    if (array->kind != AST_PATH || array_length(path) != 2 || !s->cur_receiver ||
        s->cur_receiver->def_func != s->cur_func ||
        *(Symbol **)array_get(path, 0) != s->cur_receiver) return NULL;
    Symbol *field = *(Symbol **)array_get(path, 1);
    return storable_array_field(field) ? field : NULL;
}

/* The array field an operation writes through: `self.field` (the receiver) or
   `obj.field` where `obj` is a scoped-owned local of this function. The two
   are equivalent — the object outlives the store either way — so a transfer
   into either is checked identically. `root_out`, when given, receives the
   owning object. */
static Symbol *owned_array_field_of(Sema *s, ASTNode *array, Scope *scope,
                                    Symbol **root_out) {
    if (array->kind != AST_PATH || array_length(array->as.path.parts) != 2) return NULL;
    PathSegment *base = array_get(array->as.path.parts, 0);
    PathSegment *name = array_get(array->as.path.parts, 1);
    if (base->type_args || name->type_args || name->is_static) return NULL;
    Symbol *root = array->as.path.is_global ? scope_lookup_local(s->global, base->name)
                                            : scope_lookup(scope, base->name);
    if (!root || !root->type || !root->type->members) return NULL;
    Symbol *field = scope_lookup_local(root->type->members, name->name);
    if (!storable_array_field(field)) return NULL;
    bool receiver = root == s->cur_receiver && root->def_func == s->cur_func;
    bool local = !root->is_global && root->is_owned && root->def_func == s->cur_func;
    if (!receiver && !local) return NULL;
    if (root_out) *root_out = root;
    return field;
}

static void require_owned_array_field(Sema *s, ASTNode *operation, Symbol *field) {
    (void)s; (void)operation; (void)field;
}



static void record_receiver_write(Sema *s, Symbol *field) {
    (void)s; (void)field;
}

static void infer_receiver_result(Sema *s, ASTNode *func) {
    (void)s; (void)func;
}

static bool has_array_fields(const Type *type, bool require_ownership) {
    if (!type || type->kind != TYPE_OBJ || !type->members) return false;
    for (size_t i = 0; i < array_length(type->members->symbols); i++) {
        Symbol *member = *(Symbol **)array_get(type->members->symbols, i);
        if (require_ownership ? member->owns_array_field : empty_array_field(member))
            return true;
    }
    return false;
}

static bool owned_slot_value(Sema *s, ASTNode *value) {
    return value && (shared_slot_value(value) ||
                     (!value->sema.bound_method && creates_heap_value(s, value)) ||
                     value->sema.move_source);
}

static bool check_array_slot_source(Sema *s, Symbol *root, ASTNode *value) {
    (void)s; (void)root; (void)value; return true;
}

static bool try_array_builtin(Sema *s, ASTNode *node, Scope *scope) {
    ASTNode *callee = node->as.call.callee;
    const char *name = NULL;
    ASTNode *recv = NULL;
    bool is_static = false;

    if (callee->kind == AST_PATH && array_length(callee->as.path.parts) >= 2) {
        size_t n = array_length(callee->as.path.parts);
        PathSegment *last = (PathSegment *)array_get(callee->as.path.parts, n - 1);
        name = last->name;
        is_static = last->is_static;
        recv = path_prefix(s, callee, n - 1);
    } else if (callee->kind == AST_MEMBER_ACCESS) {
        name = callee->as.member_access.member;
        is_static = callee->as.member_access.is_static;
        recv = callee->as.member_access.object;
    }
    if (!name || is_static) return false;

    int id = 0;
    if (strcmp(name, "push") == 0) id = BUILTIN_ARRAY_PUSH;
    else if (strcmp(name, "pop") == 0) id = BUILTIN_ARRAY_POP;
    else if (strcmp(name, "insert") == 0) id = BUILTIN_ARRAY_INSERT;
    else if (strcmp(name, "remove") == 0) id = BUILTIN_ARRAY_REMOVE;
    else if (strcmp(name, "swap") == 0) id = BUILTIN_ARRAY_SWAP;
    else return false;

    /* Only arrays have these methods; anything else is resolved normally. */
    borrow_inline_array(recv, scope);
    borrow_array_field(s, recv, scope);
    const char *recv_name = simple_path_name(recv);
    Symbol *recv_sym = recv_name ? (recv->as.path.is_global ? scope_lookup_local(s->global, recv_name) :
                                                           scope_lookup(scope, recv_name)) : NULL;
    /* A builtin borrows its receiver for the call and never retains it: an
       owned local receiver stays tracked (its mutations are checked by the
       slot machinery below). */
    if (recv_sym && (has_array_fields(recv_sym->type, false) ||
                     (!recv_sym->is_global && recv_sym->ownership_root &&
                      recv_sym->def_func == s->cur_func)))
        recv->sema.owned_read = true;
    Symbol *root = mark_slot_mutation(s, recv, scope, TYPE_ARRAY);
    Type *rt = recv->type ? recv->type : check_expr(s, recv, scope);
    if (!rt || rt->kind != TYPE_ARRAY) return false;
    if (rt->size != 0 && id != BUILTIN_ARRAY_SWAP)
        sema_error(s, node->token, "cannot resize a fixed-size array");

    Array *args = node->as.call.args;
    size_t argc = array_length(args);
    if (id == BUILTIN_ARRAY_SWAP) {
        if (argc != 2) sema_error(s, node->token, "'swap' expects two indices");
        for (size_t i = 0; i < argc; i++) {
            ASTNode *index = *(ASTNode **)array_get(args, i);
            Type *type = check_expr_as(s, index, scope, s->types.int_type);
            if (type->kind != TYPE_UNKNOWN && (!is_numeric(type) || is_float_type(type)))
                sema_error(s, index->token, "array index must be an integer");
        }
        node->as.call.callee = recv;
        node->sema.builtin = id;
        node->type = s->types.void_type;
        return true;
    }
    Type *et = recv->type->base;
    Symbol *field = receiver_array_field(s, recv);
    if (field && (id == BUILTIN_ARRAY_POP || id == BUILTIN_ARRAY_REMOVE)) {

        if (type_is_tagged(et) && field->owns_array_field) {
            require_owned_array_field(s, node, field);
            record_receiver_write(s, field);
            node->sema.mutated_slots = s->cur_receiver;
            node->sema.mutated_field = field;
        }
    }
    if (type_is_tagged(et)) {
        if (root) node->sema.mutated_slots = root;
        if (id == BUILTIN_ARRAY_POP || id == BUILTIN_ARRAY_REMOVE) {
            node->sema.extracted_from = root;
            if (root) root->ownership_destructive_store = true;
        }
    }
    Type *it = lookup_builtin(s, "int");
    const char *sig = (id == BUILTIN_ARRAY_PUSH)   ? "(value)"
                      : (id == BUILTIN_ARRAY_POP)  ? "()"
                      : (id == BUILTIN_ARRAY_INSERT) ? "(index, value)"
                                                   : "(index)";

    if (argc != (size_t)(id == BUILTIN_ARRAY_INSERT ? 2 : (id == BUILTIN_ARRAY_POP ? 0 : 1))) {
        sema_error(s, node->token, "'%s' expects %s, got %zu argument%s",
                   name, sig, argc, argc == 1 ? "" : "s");
    } else if (id == BUILTIN_ARRAY_PUSH || id == BUILTIN_ARRAY_INSERT) {
        if (id == BUILTIN_ARRAY_INSERT) {
            ASTNode *ix = *(ASTNode **)array_get(args, 0);
            Type *xt = check_expr_as(s, ix, scope, it);
            if (xt && xt->kind != TYPE_UNKNOWN && (!is_numeric(xt) || is_float_type(xt)))
                sema_error(s, ix->token, "array index must be an integer");
        }
        ASTNode **input = array_get(args, id == BUILTIN_ARRAY_INSERT ? 1 : 0);
        Symbol *field_root = NULL;
        Symbol *store_field = owned_array_field_of(s, recv, scope, &field_root);
        bool receiver_field = store_field && field_root == s->cur_receiver;
        bool require = receiver_field && store_field->owns_array_field;
        bool is_transfer = store_field && ((*input)->kind == AST_CALL || require);
        Type *vt;
        if (is_transfer) {
            bool transferred = false;
            vt = check_owned_field_input(s, input, scope, et, require, &transferred);
            if (transferred || require) {
                require_owned_array_field(s, node, store_field);
                if (receiver_field) {
                    record_receiver_write(s, store_field);
                    node->sema.mutated_field = store_field;
                }
            }
        } else {
            vt = check_slot_input(s, *input, scope, et,
                                  store_field ? field_root : node->sema.mutated_slots, false);
            /* A fresh value into a local's owning array field adopts it exactly
               as through the receiver. A borrowed store stays an ordinary
               store; the runtime guard rejects it when the field's storage
               owns its elements. */
            if (store_field && type_is_tagged(et) && owned_slot_value(s, *input))
                require_owned_array_field(s, node, store_field);
        }
        ASTNode *x = *input;
        if (root && root->owns_array_slots && type_is_tagged(et) && !check_array_slot_source(s, root, x))
            root->owns_array_slots = false;
        if (!assignable(s, et, vt)) {
            char want[64], got[64];
            type_str(et, want, sizeof(want));
            type_str(vt, got, sizeof(got));
            sema_error(s, x->token, "cannot store '%s' in an array of '%s'", got, want);
        }
    } else if (id == BUILTIN_ARRAY_REMOVE) {
        ASTNode *ix = *(ASTNode **)array_get(args, 0);
        Type *xt = check_expr_as(s, ix, scope, it);
        if (xt && xt->kind != TYPE_UNKNOWN && (!is_numeric(xt) || is_float_type(xt)))
            sema_error(s, ix->token, "array index must be an integer");
    }

    node->as.call.callee = recv;
    node->sema.builtin = id;
    node->type = (id == BUILTIN_ARRAY_PUSH || id == BUILTIN_ARRAY_INSERT)
                     ? s->types.void_type : et;
    return true;
}

static Type *check_argument_expr(Sema *s, ASTNode *node, Scope *scope) {
    if (node->kind != AST_ARRAY_LITERAL || node->as.array.repeat)
        return check_expr(s, node, scope);
    Type *elem = s->types.unknown;
    bool mixed = false;
    Array *elements = node->as.array.elements;
    for (size_t i = 0; i < array_length(elements); i++) {
        ASTNode *e = *(ASTNode **)array_get(elements, i);
        Type *et = check_argument_expr(s, e, scope);
        record_borrow_escape(s, e, scope, true);
        if (!i) elem = et;
        else if (elem == et || assignable(s, elem, et)) continue;
        else if (assignable(s, et, elem)) elem = et;
        else mixed = true;
    }
    node->type = type_array(&s->types, mixed ? s->types.unknown : elem, 0);
    return node->type;
}

/* Coerce a call's array/table literal arguments to the resolved parameters, so
   a literal that builds a packed value or a nominal object takes the
   parameter's type rather than its own. */
static void coerce_call_args(Sema *s, Scope *scope, Array *args, Type *ft) {
    if (!ft || ft->kind != TYPE_FUNC) return;
    size_t argc = array_length(args);
    for (size_t i = 0; i < argc && i < ft->param_count; i++) {
        ASTNode *arg = *(ASTNode **)array_get(args, i);
        if (type_is_storage_reference(ft->params[i]) || type_is_storage_reference(arg->type) ||
            arg->kind == AST_CONDITIONAL_EXPR)
            check_expr_as(s, arg, scope, ft->params[i]);
        else if (arg->kind == AST_ARRAY_LITERAL && is_packed_agg(ft->params[i]))
            coerce_packed_literal(s, arg, ft->params[i]);
        else if (arg->kind == AST_ARRAY_LITERAL && ft->params[i]->kind == TYPE_ARRAY)
            check_expr_as(s, arg, scope, ft->params[i]);
        else if (arg->kind == AST_TABLE_LITERAL && is_nominal_obj(s, ft->params[i]))
            check_expr_as(s, arg, scope, ft->params[i]);
        else {
            bool neg;
            unsigned long long mag;
            if (literal_int_value(arg, &neg, &mag))   /* an integer literal */
                check_expr_as(s, arg, scope, ft->params[i]);
            else if (arg->kind == AST_NUMBER_LITERAL && arg->token.kind == TOKEN_FLOAT)
                adapt_literal_to(s, arg, ft->params[i]);   /* a float literal */
        }
    }
}

/* A method call's own explicit type arguments: `xs.map<int>(f)`. */
static Type *c_variadic_call(Sema *s, ASTNode *node, Symbol *root, Scope *scope) {
    Type *declared = root->type; size_t argc = array_length(node->as.call.args), fixed = declared->c_fixed;
    if (argc < fixed || argc > 64) {
        sema_error(s, node->token, "C variadic call requires %zu to 64 arguments", fixed); return node->type = s->types.unknown;
    }
    Type **parameters = arena_alloc(s->arena, (argc ? argc : 1) * sizeof *parameters);
    if (!parameters) { sema_error(s, node->token, "out of memory specializing C variadic call"); return node->type = s->types.unknown; }
    for (size_t i = 0; i < argc; i++) {
        ASTNode *argument = *(ASTNode **)array_get(node->as.call.args, i);
        if (i < fixed) {
            parameters[i] = declared->params[i];
            Type *actual = check_expr_as(s, argument, scope, parameters[i]);
            if (!assignable(s, parameters[i], actual)) sema_error(s, argument->token, "C fixed argument %zu has the wrong type", i + 1);
        } else {
            Type *type = argument->type ? argument->type : check_expr(s, argument, scope);
            if (type && type->kind == TYPE_ENUM) type = type->base;
            if (type && type->kind == TYPE_PACKED && !type->count && source_c_type(s, type, false, 0)) {
                parameters[i] = type->is_float ? s->types.double_type : type->size < 4 ? s->types.int_type : type;
            } else if ((type_is_storage_reference(type) || (type && type->kind == TYPE_CFUNC)) && source_c_type(s, type, false, 0)) parameters[i] = type;
            else {
                sema_error(s, argument->token, "C variadic arguments require scalar values or explicit C pointers; convert Strings with to_cstr()");
                return node->type = s->types.unknown;
            }
        }
    }
    Type *signature = type_c_variadic(&s->types, parameters, argc, declared->ret, fixed);
    uint64_t hash = type_native_abi_hash(s->arena, signature);
    if (!hash) { sema_error(s, node->token, "unsupported C variadic argument layout"); return node->type = s->types.unknown; }
    const NativeDecl *original = native_catalog_at(&s->natives, root->native_id);
    char name[768], text[8192];
    snprintf(name, sizeof name, "%s_v%016llx", original->name, (unsigned long long)hash);
    type_str(signature, text, sizeof text);
    if (strlen(name) == sizeof name - 1 || strlen(text) == sizeof text - 1) {
        sema_error(s, node->token, "C variadic call signature is too long"); return node->type = s->types.unknown;
    }
    int id = declaration_find(s, name);
    ASTNode *declaration = NULL;
    if (id < 0) {
        const SourceNative *source = NULL;
        for (size_t i = 0; i < array_length(s->source_natives); i++) {
            SourceNative *item = array_get(s->source_natives, i);
            if (item->declaration->sema.native_id == root->native_id) { source = item; break; }
        }
        NativeDecl *items = arena_alloc(s->arena, (s->natives.count + 1) * sizeof *items);
        declaration = arena_alloc(s->arena, sizeof *declaration);
        if (!source || !items || !declaration) { sema_error(s, node->token, "cannot specialize a non-source C variadic declaration"); return node->type = s->types.unknown; }
        SourceNative copy = *source;
        *declaration = *source->declaration; declaration->type = signature;
        id = (int)s->natives.count; declaration->sema.native_id = id;
        memcpy(items, s->natives.items, s->natives.count * sizeof *items);
        items[id] = (NativeDecl){arena_strndup(s->arena, name, strlen(name)), arena_strndup(s->arena, text, strlen(text)), true, false, hash};
        s->natives = (NativeCatalog){items, s->natives.count + 1};
        copy.declaration = declaration;
        if (array_push(s->source_natives, &copy)) { sema_error(s, node->token, "out of memory recording C variadic import"); return node->type = s->types.unknown; }
    } else for (size_t i = 0; i < array_length(s->source_natives); i++) {
        SourceNative *item = array_get(s->source_natives, i);
        if (item->declaration->sema.native_id == id) { declaration = item->declaration; break; }
    }
    Symbol *instance = arena_alloc(s->arena, sizeof *instance);
    if (!instance) { sema_error(s, node->token, "out of memory specializing C variadic symbol"); return node->type = s->types.unknown; }
    *instance = *root; instance->type = signature; instance->native_id = id; instance->next = NULL; instance->decl = declaration;
    node->as.call.callee->sym = instance; node->as.call.callee->type = signature;
    if (node->as.call.callee->sema.syms && array_length(node->as.call.callee->sema.syms))
        *(Symbol **)array_back(node->as.call.callee->sema.syms) = instance;
    node->sema.builtin = BUILTIN_C_VARIADIC_CALL; return node->type = signature->ret;
}

static Array *method_type_args(ASTNode *callee) {
    if (callee && callee->sema.method_type_args) return callee->sema.method_type_args;
    if (!callee || callee->kind != AST_PATH) return NULL;
    size_t n = array_length(callee->as.path.parts);
    if (n == 0) return NULL;
    PathSegment *last = (PathSegment *)array_get(callee->as.path.parts, n - 1);
    return last->type_args;
}

/* `obj.method(args)` — sugar for `T::method(obj, args)`, where `method` is a
   function member of `obj`'s type whose first parameter is the receiver. On
   success the receiver becomes argument 0 and the callee's symbol/type are
   set; returns NULL when the call is not a method call, so the caller falls
   back to the ordinary rules. */
static bool native_methods_borrow_receiver(Sema *s, Type *receiver, const char *name) {
    if (!receiver || !receiver->members) return false;
    bool found = false;
    Array *members = receiver->members->symbols;
    for (size_t i = 0; i < array_length(members); i++) {
        Symbol *member = *(Symbol **)array_get(members, i);
        if (!member || strcmp(member->name, name) != 0) continue;
        if (!member->is_method || !declaration_borrows(s, member->native_id)) return false;
        found = true;
    }
    return found;
}

static bool direct_native_borrows(Sema *s, ASTNode *callee, Scope *scope) {
    if (!callee || callee->kind != AST_PATH) return false;
    if (callee->as.path.is_global) return false;
    Array *parts = callee->as.path.parts;
    if (array_length(parts) == 2 && !((PathSegment *)array_get(parts, 0))->is_static) {
        /* `Type::native(...)`: a qualified static call names the type, so the
           audited-borrow check reads the type's own member. */
        PathSegment *head = (PathSegment *)array_get(parts, 0);
        PathSegment *tail = (PathSegment *)array_get(parts, 1);
        if (head->is_static || head->type_args || tail->type_args) return false;
        Symbol *owner = scope_lookup(scope, head->name);
        if (!owner || owner->kind != SYM_TYPE || !owner->type || !owner->type->members)
            return false;
        bool found = false;
        Array *members = owner->type->members->symbols;
        for (size_t i = 0; i < array_length(members); i++) {
            Symbol *member = *(Symbol **)array_get(members, i);
            if (!member || strcmp(member->name, tail->name) != 0) continue;
            if (member->native_id < 0 || !declaration_borrows(s, member->native_id))
                return false;
            found = true;
        }
        return found;
    }
    const char *name = simple_path_name(callee);
    if (!name) return false;
    bool found = false;
    for (Scope *at = callee->as.path.is_global ? s->global : scope; at; at = at->parent) {
        for (size_t i = 0; i < array_length(at->symbols); i++) {
            Symbol *sym = *(Symbol **)array_get(at->symbols, i);
            if (!sym || strcmp(sym->name, name) != 0) continue;
            if (!declaration_borrows(s, sym->native_id)) return false;
            found = true;
        }
    }
    return found;
}

static Type *try_method_call(Sema *s, ASTNode *node, Scope *scope, Type **arg_types) {
    ASTNode *callee = node->as.call.callee;
    ASTNode *recv = NULL;
    const char *name = NULL;
    Token member_token = callee->token;
    Array *written_method_args = method_type_args(callee);

    if (callee->kind == AST_PATH && array_length(callee->as.path.parts) >= 2) {
        size_t n = array_length(callee->as.path.parts);
        PathSegment *last = (PathSegment *)array_get(callee->as.path.parts, n - 1);
        if (last->is_static) return NULL;   /* `T::m(...)` is an explicit call */
        name = last->name;
        member_token = last->tok;
        recv = path_prefix(s, callee, n - 1);
    } else if (callee->kind == AST_MEMBER_ACCESS) {
        if (callee->as.member_access.is_static) return NULL;
        name = callee->as.member_access.member;
        member_token = callee->as.member_access.member_tok;
        recv = callee->as.member_access.object;
    } else {
        return NULL;
    }

    const char *local = simple_path_name(recv);
    bool super_call = local && strcmp(local, "super") == 0;
    if (super_call) {
        if (!s->cur_owner || !s->cur_owner->super_type || !s->cur_receiver) {
            sema_error(s, callee->token, "super requires an instance method of a derived type");
            return s->types.unknown;
        }
        PathSegment *first = array_get(recv->as.path.parts, 0);
        first->name = "self";
        callee->kind = AST_MEMBER_ACCESS;
        callee->as.member_access.object = recv;
        callee->as.member_access.member = name;
        callee->as.member_access.member_tok = member_token;
        callee->as.member_access.is_static = false;
        callee->sema.super_call = true;
        local = "self";
    }
    Symbol *receiver = local ? (recv->as.path.is_global ? scope_lookup_local(s->global, local)
                                                       : scope_lookup(scope, local)) : NULL;
    if (receiver && !receiver->is_global && native_methods_borrow_receiver(s, receiver->type, name))
        recv->sema.owned_read = true;
    bool check_receiver = receiver && has_array_fields(receiver->type, false);
    /* An owned local receiver keeps its tracked borrow when the method has a
       checkable body. Mark the read before the receiver resolves — the plain
       path read would otherwise escape the root — and prove the borrow after
       the overload is picked. */
    bool owned_receiver = receiver && !receiver->is_global &&
                          receiver->ownership_root && receiver->def_func == s->cur_func;
    if (!check_receiver && owned_receiver && receiver->type && receiver->type->members) {
        Array *members = receiver->type->members->symbols;
        for (size_t i = 0; i < array_length(members); i++) {
            Symbol *member = *(Symbol **)array_get(members, i);
            if (member && member->is_method && !member->is_static &&
                strcmp(member->name, name) == 0 && known_callback_literal(member)) {
                recv->sema.owned_read = true;
                break;
            }
        }
    }
    if (check_receiver) recv->sema.owned_read = true;

    /* The receiver may already be checked: a chained call (`a.b().c()`) probes
       it through `try_array_builtin` first, and re-checking a call node would
       prepend its receiver argument a second time. While it resolves here the
       read is a tentative borrow (`s->in_receiver`), verified once the method
       below is picked. */
    s->in_receiver++;
    Type *rt = recv->type ? recv->type : check_expr(s, recv, scope);
    rt = reference_read(s, recv, rt);
    if (super_call) rt = s->cur_owner->super_type;
    if (rt && rt->referent) rt = rt->referent;
    s->in_receiver--;
    /* A dot on a type is the other half of the `::` rule: catch it here so the
       message says what to write, instead of "no matching method". */
    if (recv->sym && recv->sym->kind == SYM_TYPE) {
        sema_error(s, callee->token, "use '::' to call a member of type '%s'",
                   recv->sym->name);
        return s->types.unknown;   /* reported: stop the fallback from repeating it */
    }
    if (!rt || rt->kind == TYPE_UNKNOWN || !rt->members) return NULL;

    /* A method is a function member whose first parameter takes the receiver:
       a static (`T::m`, one per type) is called directly, an instance member
       is read from the instance and called with it. A function member whose
       first parameter is not the receiver is a value (a callback), so
       `g.f(x)` calls it with exactly `x`. */
    Array *all = arena_array_new(s->arena, sizeof(Symbol *));
    Array *cands = arena_array_new(s->arena, sizeof(Symbol *));
    collect_scope_symbols(rt->members, name, all);
    Symbol *tmpl = NULL;   /* a generic method: the fallback when nothing matches */
    for (size_t i = 0; i < array_length(all); i++) {
        Symbol *sym = *(Symbol **)array_get(all, i);
        if (!sym || !sym->type || sym->type->kind != TYPE_FUNC) continue;
        if (sym->is_static || !sym->is_method) continue;
        if (sym->is_generic) {
            if (!tmpl) tmpl = sym;   /* its real signature is per instantiation */
            continue;
        }
        if (sym->type->param_count >= 1 &&
                   assignable(s, sym->type->params[0], rt)) {
            array_push(cands, &sym);
        }
    }
    if (array_length(cands) == 0 && !tmpl) return NULL;

    /* Match with the receiver as the first argument. */
    Array *args = node->as.call.args;
    size_t argc = array_length(args);
    Array *full = arena_array_new(s->arena, sizeof(ASTNode *));
    array_push(full, &recv);
    for (size_t i = 0; i < argc; i++) {
        ASTNode *a = *(ASTNode **)array_get(args, i);
        array_push(full, &a);
    }
    Type **full_types = (Type **)arena_alloc(s->arena, sizeof(Type *) * (argc + 1));
    full_types[0] = rt;
    for (size_t i = 0; i < argc; i++) full_types[i + 1] = arg_types[i];

    Symbol *m = pick_overload(s, cands, full, full_types, argc + 1,
                              callee->token, "method", name);
    if (!m && tmpl) {
        /* No concrete method matched: a generic method is the fallback. Its own
           type arguments are written (`xs.map<int>(f)`) or inferred from the
           call's arguments. */
        Symbol *isym = resolve_generic_call(s, tmpl, written_method_args, arg_types,
                                            argc, scope, callee->token, tmpl->declaring_type ? tmpl->declaring_type : rt);
        if (!isym) return s->types.unknown;   /* reported */
        node->as.call.args = full;            /* the receiver becomes argument 0 */
        callee->sym = isym;
        return isym->type;
    }
    if (!m) {
        char rn[64];
        type_str(rt, rn, sizeof(rn));
        sema_error(s, callee->token, "no matching method '%s' for '%s'", name, rn);
        m = *(Symbol **)array_get(cands, 0);
    }
    ASTNode *method = known_callback_literal(m);
    if (method && method->sema.receiver_result_field &&
        method->sema.receiver_result_field->owns_array_field) {
        node->sema.borrowed_array_field = method->sema.receiver_result_field;
        node->sema.borrowed_receiver = receiver ? receiver : checked_projection_base(recv);
    }
    if (check_receiver || owned_receiver) {
        if (!check_receiver) recv->sema.owned_read = true;

        callee->sema.owned_read = true;
    }
    /* A deep receiver (`j.members.set(...)`) borrows through the field chain:
       the borrow's root is the owned local the chain starts at, proven the
       same way as a bare-name receiver. */
    Symbol *borrow_root = receiver;
    if (!borrow_root) {
        Symbol *base = checked_projection_base(recv);
        if (base && !base->is_global && base->ownership_root &&
            base->def_func == s->cur_func)
            borrow_root = base;
    }
    if (borrow_root && !receiver) {
        recv->sema.owned_read = true;

        callee->sema.owned_read = true;
    }

    if (m->is_global) {
        callee->sym = m;   /* a static is called directly */
    } else {
        /* An instance member: resolve the member read, so codegen loads the
           function value from the instance and calls it with the receiver. */
        s->in_receiver++;
        check_expr(s, callee, scope);
        s->in_receiver--;
        /* Keep the overload `pick_overload` chose: the read above selects the
           last member of that name, which is a different function whenever the
           name is overloaded. */
        callee->sym = m;
        callee->type = m->type;
        /* A call is not a value read: the receiver is passed as argument 0 by
           the sugar, so the callee stays unbound. */
        callee->sema.bound_method = false;
        if (callee->kind == AST_PATH && callee->sema.syms &&
            array_length(callee->sema.syms) > 0)
            *(Symbol **)array_get(callee->sema.syms,
                                  array_length(callee->sema.syms) - 1) = m;
    }
    node->as.call.args = full;   /* the receiver becomes argument 0 */
    return m->type;
}

/* Only built-in indexing and plain instance fields preserve a local's
   lifetime. Custom indexing and bound methods can publish the receiver. */
static Type *projection_field(Type *type, const char *name) {
    Symbol *field = type && type->members ? scope_lookup_local(type->members, name) : NULL;
    return field && field->kind == SYM_MEMBER && !field->is_static &&
           !field->is_global && !field->is_method ? field->type : NULL;
}

static Type *local_projection(ASTNode *node, Scope *scope, ASTNode **path) {
    if (!node) return NULL;
    switch (node->kind) {
        case AST_PATH: {
            Array *parts = node->as.path.parts;
            if (node->as.path.is_global || !array_length(parts)) return NULL;
            PathSegment *first = array_get(parts, 0);
            Symbol *sym = scope_lookup(scope, first->name);
            if (!sym || (!sym->ownership_root && !sym->is_receiver) || first->type_args) return NULL;
            Type *type = sym->type;
            for (size_t i = 1; type && i < array_length(parts); i++) {
                PathSegment *part = array_get(parts, i);
                if (part->is_static || part->type_args) return NULL;
                type = projection_field(type, part->name);
            }
            if (type) *path = node;
            return type;
        }
        case AST_INDEX: {
            Type *type = local_projection(node->as.index.target, scope, path);
            return type && type->kind == TYPE_ARRAY ? type->base : NULL;
        }
        case AST_MEMBER_ACCESS:
            if (node->as.member_access.is_static) return NULL;
            return projection_field(local_projection(node->as.member_access.object, scope, path),
                                    node->as.member_access.member);
        default:
            return NULL;
    }
}

static ASTNode *mark_projection_read(ASTNode *node, Scope *scope, bool alias) {
    ASTNode *path = NULL;
    Type *type = local_projection(node, scope, &path);
    if (!type || (!alias && type_is_tagged(type))) return NULL;
    path->sema.owned_read = true;
    return path;
}

static void expand_value_arguments(Sema *s, ASTNode *call, Scope *scope) {
    Array *args = call->as.call.args;
    bool expands = false;
    for (size_t i = 0; i < array_length(args); i++)
        if ((*(ASTNode **)array_get(args, i))->kind == AST_PACK_EXPANSION) expands = true;
    if (!expands) return;
    Array *flat = arena_array_new(s->arena, sizeof(ASTNode *));
    for (size_t i = 0; i < array_length(args); i++) {
        ASTNode *arg = *(ASTNode **)array_get(args, i);
        if (arg->kind != AST_PACK_EXPANSION) { array_push(flat, &arg); continue; }
        ASTNode *source = arg->as.unary.operand;
        bool moving = source && source->kind == AST_UNARY_EXPR &&
                      source->as.unary.op.length == 4 &&
                      !memcmp(source->as.unary.op.start, "move", 4);
        if (moving) source = source->as.unary.operand;
        const char *name = simple_path_name(source);
        Symbol *pack = name && !source->as.path.is_global ? lookup_value_name(s, scope, name) : NULL;
        if (!pack || !pack->value_pack) {
            sema_error(s, arg->token, "a value expansion requires a declared value parameter pack");
            continue;
        }
        for (size_t j = 0; j < array_length(pack->value_pack); j++) {
            ASTNode *param = *(ASTNode **)array_get(pack->value_pack, j);
            ASTNode *value = ast_node_new(s->arena, AST_PATH, source->token);
            value->as.path.parts = arena_array_new(s->arena, sizeof(PathSegment));
            PathSegment part = {(char *)param->as.param.name, false, NULL, source->token};
            array_push(value->as.path.parts, &part);
            if (moving) {
                ASTNode *move = ast_node_new(s->arena, AST_UNARY_EXPR, arg->as.unary.operand->token);
                move->as.unary.op = arg->as.unary.operand->as.unary.op;
                move->as.unary.operand = value;
                value = move;
            }
            array_push(flat, &value);
        }
    }
    call->as.call.args = flat;
}

static Type *check_expr(Sema *s, ASTNode *node, Scope *scope) {
    if (node && node->sema.construction_receiver) return node->type;
    qualify_receiver_expr(s, node, scope);
    if (node) node->sema.access_owner = s->access_owner;
    if (!node) return s->types.void_type;

    switch (node->kind) {
        case AST_BOOL_LITERAL:
            return node->type = s->types.bool_type;
        case AST_NUMBER_LITERAL:
            if (node->token.kind == TOKEN_FLOAT) {
                /* A float literal is a `float`; the lowercase `f` suffix only
                   says so out loud. A `double` is spelled out — `double d =
                   1.5` (the literal takes that type whole, see
                   `adapt_literal_to`) or `double(x)` (decision 10). */
                node->type = s->types.float_type;
            } else {
                /* A bare literal is the smallest of `int` / `int64` / `uint64`
                   that holds the value; anything larger is out of range. */
                bool neg;
                unsigned long long mag;
                if (!literal_int_value(node, &neg, &mag)) {
                    sema_error(s, node->token, "integer literal does not fit 'uint64'");
                    node->type = s->types.unknown;
                } else if (mag <= 2147483647ull) node->type = lookup_builtin(s, "int");
                else if (mag <= 9223372036854775807ull)
                    node->type = lookup_builtin(s, "int64");
                else if (mag <= 18446744073709551615ull)
                    node->type = lookup_builtin(s, "uint64");
                else {
                    sema_error(s, node->token, "integer literal does not fit 'uint64'");
                    node->type = s->types.unknown;
                }
            }
            return node->type;

        case AST_STRING_LITERAL:
            node->type = s->types.string;
            return node->type;

        case AST_CHAR_LITERAL:
            node->type = s->types.byte;
            return node->type;

        case AST_INTERPOLATED_STRING: {
            Array *parts = node->as.interpolated.parts;
            for (size_t i = 0; i < array_length(parts); i++) {
                ASTNode *part = *(ASTNode **)array_get(parts, i);
                if (part->kind == AST_PATH) part->sema.owned_read = true;
                Type *pt = check_expr(s, part, scope);
                pt = reference_read(s, part, pt);
                if (type_is_storage_reference(pt))
                    sema_error(s, part->token, "cannot interpolate opaque or nested reference storage");
                if (is_void_type(pt))
                    sema_error(s, part->token, "cannot interpolate a value of type 'void'");
                else if (is_packed_agg(pt))
                    sema_error(s, part->token,
                               "cannot interpolate struct value '%s' yet", pt->name);
            }
            node->type = s->types.string;
            return node->type;
        }

        case AST_PATH: {
            Type *t = resolve_path(s, node, scope);
            if (!s->in_callee && node->sym && node->sym->native_id >= 0 &&
                (node->sym->native_id == declaration_find(s, "ob_free") ||
                 is_private_release(s, node->sym->native_id))) {
                sema_error(s, node->token, "a release primitive must be called directly");
                return node->type = s->types.unknown;
            }
            Symbol *first = array_length(node->sema.syms)
                                ? *(Symbol **)array_get(node->sema.syms, 0) : node->sym;
            if (first && (first->ownership_root || (first->is_global && first->kind == SYM_VALUE))) {
                size_t n = array_length(node->as.path.parts);
                bool inline_member = n > 1 && t && t->kind != TYPE_UNKNOWN &&
                                     !type_is_tagged(t);
                bool callable = !first->is_global && n == 1 && s->in_callee &&
                                t && t->kind == TYPE_FUNC;
                bool reads_only = inline_member || callable || node->sema.owned_read ||
                                  (s->in_receiver && first && !first->is_global &&
                                   first->ownership_root && first->def_func == s->cur_func);
                if (!reads_only ||
                    (!first->is_global && first->def_func != s->cur_func &&
                     !inferred_return_capture(s, first)))
                    ownership_escape_site(s, first, node->token);
            }
            /* A lone type name is not a value: it is only meaningful in a type,
               as a constructor callee (`T()`), or followed by `::member`. */
            if (node->sym && node->sym->kind == SYM_TYPE &&
                array_length(node->as.path.parts) == 1)
                sema_error(s, node->token, "'%s' is a type, not a value", node->sym->name);
            /* A method read from a receiver remembers it. */
            if (bind_method(s, node, node->sym, bound_receiver_type(s, node),
                            node->sym ? node->sym->name : NULL, scope))
                return node->type;
            return t;
        }

        case AST_NULL:
            node->type = s->types.null_type;
            return node->type;

        case AST_MEMBER_ACCESS: {
            mark_projection_read(node, scope, false);
            /* The receiver may already be checked: resolving a method callee
               re-enters here (`try_method_call`), and re-checking a call node
               would prepend its receiver argument a second time. */
            ASTNode *obj_node = node->as.member_access.object;
            Type *obj = obj_node->type ? obj_node->type : check_expr(s, obj_node, scope);
            Type *result = s->types.unknown;
            if (obj && obj->members) {
                Symbol *m = scope_lookup_local(obj->members, node->as.member_access.member);
                if (m) {
                    if (!(s->in_callee && m->type && m->type->kind == TYPE_FUNC))
                        check_access(s, m, node->as.member_access.member_tok.length ? node->as.member_access.member_tok : node->token);
                    result = m->type;
                    node->sym = m;
                    /* A method read from a receiver remembers it. */
                    if (bind_method(s, node, m, obj, node->as.member_access.member, scope))
                        return node->type;
                } else {
                    char on[64];
                    type_str(obj, on, sizeof(on));
                    sema_error(s, node->token, "type '%s' has no member '%s'",
                               on, node->as.member_access.member);
                }
            }
            node->type = result;
            return result;
        }

        case AST_PACK_EXPANSION:
            sema_error(s, node->token, "a value pack can only expand inside a call argument list");
            return node->type = s->types.unknown;
        case AST_CALL: {
            expand_value_arguments(s, node, scope);
            if (node->sema.builtin >= BUILTIN_THREAD_SPAWN && node->sema.builtin <= BUILTIN_THREAD_OUTCOME_VALUE) return node->type;
            if (node->sema.builtin >= BUILTIN_CALLBACK_NEW && node->sema.builtin <= BUILTIN_CFUNC_CALL) return node->type;
            if (node->sema.builtin == BUILTIN_CVARARGS_FORMAT || node->sema.builtin == BUILTIN_C_VARIADIC_CALL) return node->type;
            const char *callback_entry = simple_path_name(node->as.call.callee);
            if (callback_entry && !strcmp(callback_entry, "__cvarargs_format")) {
                ProgramUnit *unit = unit_for_file(s, s->diag->file);
                if (!unit || !unit->is_prelude || array_length(node->as.call.args) != 2) {
                    sema_error(s, node->token, "C varargs formatting primitive is private to the prelude");
                    return node->type = s->types.unknown;
                }
                Type **parameters = arena_alloc(s->arena, 2 * sizeof *parameters);
                parameters[0] = type_reference(&s->types, s->types.byte); parameters[1] = s->types.c_va_list;
                for (size_t i = 0; i < 2; i++) {
                    Type *actual = check_expr_as(s, *(ASTNode **)array_get(node->as.call.args, i), scope, parameters[i]);
                    if (!assignable(s, parameters[i], actual)) sema_error(s, node->token, "CVarArgs::format needs a C format string and a borrowed CVaList");
                }
                node->sema.builtin = BUILTIN_CVARARGS_FORMAT; node->type = s->types.string;
                node->as.call.callee->type = type_func(&s->types, parameters, 2, node->type);
                return node->type;
            }
            if (callback_entry && (!strcmp(callback_entry, "__callback_new") || !strcmp(callback_entry, "__callback_pointer") || !strcmp(callback_entry, "__callback_error") || !strcmp(callback_entry, "__callback_trace"))) {
                ProgramUnit *unit = unit_for_file(s, s->diag->file);
                if (!unit || !unit->is_prelude || array_length(node->as.call.args) != 1) {
                    sema_error(s, node->token, "callback entry primitive is private to the prelude");
                    return node->type = s->types.unknown;
                }
                ASTNode *argument = *(ASTNode **)array_get(node->as.call.args, 0);
                Type *actual = check_expr(s, argument, scope);
                bool create = !strcmp(callback_entry, "__callback_new");
                Type *signature = create ? actual : type_is_callback(actual) ? *(Type **)array_get(actual->type_args, 0) : NULL;
                if (!source_c_signature(s, signature, 0)) {
                    sema_error(s, node->token, "Callback<T> requires an exact C-compatible function signature");
                    return node->type = s->types.unknown;
                }
                if (create) {
                    Symbol *name = scope_lookup_local(s->global, "Callback");
                    Array *args = arena_array_new(s->arena, sizeof(Type *)); array_push(args, &signature);
                    node->type = instantiate_template(s, name->type, args, node->token);
                    node->sema.builtin = BUILTIN_CALLBACK_NEW;
                } else {
                    node->type = type_cfunc(&s->types, signature);
                    node->sema.builtin = BUILTIN_CALLBACK_POINTER;
                    if (!strcmp(callback_entry, "__callback_error") || !strcmp(callback_entry, "__callback_trace")) {
                        node->type = s->types.string;
                        node->sema.builtin = !strcmp(callback_entry, "__callback_trace") ? BUILTIN_CALLBACK_TRACE : BUILTIN_CALLBACK_ERROR;
                    }
                }
                Type **parameters = arena_alloc(s->arena, sizeof *parameters); *parameters = actual;
                bool move = create;
                node->as.call.callee->type = type_func_modes(&s->types, parameters, &move, 1, node->type);
                return node->type;
            }
            ASTNode *thread_core = node->as.call.callee;
            Array *thread_parts = thread_core->kind == AST_PATH ? thread_core->as.path.parts : NULL;
            size_t thread_argc = array_length(node->as.call.args);
            Symbol *thread_name = array_length(thread_parts) == 2 ?
                scope_lookup(thread_core->as.path.is_global ? s->global : scope, ((PathSegment *)array_get(thread_parts, 0))->name) : NULL;
            if (thread_name && thread_name->kind == SYM_TYPE && thread_name->type->thread_handle &&
                !strcmp(((PathSegment *)array_get(thread_parts, 1))->name, "spawn") &&
                ((PathSegment *)array_get(thread_parts, 1))->is_static) {
                if (!thread_argc) { sema_error(s, node->token, "Thread::spawn needs a worker as its last argument"); return node->type = s->types.unknown; }
                if (((PathSegment *)array_get(thread_parts, 0))->type_args || ((PathSegment *)array_get(thread_parts, 1))->type_args)
                    sema_error(s, node->token, "Thread::spawn infers its result type from the worker");
                ASTNode *worker = *(ASTNode **)array_get(node->as.call.args, thread_argc - 1);
                Type *operation = check_expr(s, worker, scope);
                if (!operation || operation->kind != TYPE_FUNC || operation->param_count + 1 != thread_argc) {
                    sema_error(s, node->token, "Thread::spawn inputs must match a concrete worker function"); return node->type = s->types.unknown;
                }
                for (size_t i = 0; i + 1 < thread_argc; i++) {
                    ASTNode *argument = *(ASTNode **)array_get(node->as.call.args, i);
                    Type *actual = check_expr_as(s, argument, scope, operation->params[i]);
                    if (!assignable(s, operation->params[i], actual))
                        sema_error(s, argument->token, "Thread::spawn input %zu does not match the worker parameter", i + 1);
                }
                Array *types = arena_array_new(s->arena, sizeof(Type *));
                if (!types || array_push(types, &operation->ret) != 0) {
                    sema_error(s, node->token, "out of memory specializing Thread::spawn"); return node->type = s->types.unknown;
                }
                node->type = instantiate_template(s, thread_name->type, types, node->token);
                node->sema.builtin = BUILTIN_THREAD_SPAWN;
                Type **signature = arena_alloc(s->arena, thread_argc * sizeof *signature);
                if (!signature) { sema_error(s, node->token, "out of memory specializing Thread::spawn"); return node->type = s->types.unknown; }
                for (size_t i = 0; i + 1 < thread_argc; i++) signature[i] = operation->params[i];
                signature[thread_argc - 1] = operation;
                thread_core->type = type_func(&s->types, signature, thread_argc, node->type);
                return node->type;
            }
            const char *entry = thread_core->kind == AST_PATH && array_length(thread_parts) == 1 ?
                ((PathSegment *)array_get(thread_parts, 0))->name : NULL;
            int thread_builtin = entry && !strcmp(entry, "__thread_join") ? BUILTIN_THREAD_JOIN :
                entry && !strcmp(entry, "__thread_join_result") ? BUILTIN_THREAD_JOIN_RESULT :
                entry && !strcmp(entry, "__thread_outcome_ok") ? BUILTIN_THREAD_OUTCOME_OK :
                entry && !strcmp(entry, "__thread_outcome_error") ? BUILTIN_THREAD_OUTCOME_ERROR :
                entry && !strcmp(entry, "__thread_outcome_trace") ? BUILTIN_THREAD_OUTCOME_TRACE :
                entry && !strcmp(entry, "__thread_outcome_value") ? BUILTIN_THREAD_OUTCOME_VALUE : 0;
            if (thread_builtin) {
                ProgramUnit *unit = unit_for_file(s, s->diag->file);
                if (!unit || !unit->is_prelude || thread_argc != 1) {
                    sema_error(s, node->token, "thread entry primitive is private to the prelude"); return node->type = s->types.unknown;
                }
                Type *handle = check_expr(s, *(ASTNode **)array_get(node->as.call.args, 0), scope);
                bool join = thread_builtin == BUILTIN_THREAD_JOIN || thread_builtin == BUILTIN_THREAD_JOIN_RESULT;
                if (join ? !type_is_thread(handle) : !type_is_thread_outcome(handle)) {
                    sema_error(s, node->token, "thread operation requires its concrete Thread<T>/ThreadOutcome<T> receiver");
                    return node->type = s->types.unknown;
                }
                node->sema.builtin = thread_builtin;
                Type *value = *(Type **)array_get(handle->type_args, 0);
                node->type = value;
                if (thread_builtin == BUILTIN_THREAD_JOIN_RESULT) {
                    Symbol *outcome = scope_lookup_local(s->global, "ThreadOutcome");
                    Array *types = arena_array_new(s->arena, sizeof(Type *));
                    if (!outcome || !outcome->type->thread_outcome || !types || array_push(types, &value) != 0) {
                        sema_error(s, node->token, "cannot specialize ThreadOutcome"); return node->type = s->types.unknown;
                    }
                    node->type = instantiate_template(s, outcome->type, types, node->token);
                } else if (thread_builtin == BUILTIN_THREAD_OUTCOME_OK) node->type = s->types.int_type;
                else if (thread_builtin == BUILTIN_THREAD_OUTCOME_ERROR || thread_builtin == BUILTIN_THREAD_OUTCOME_TRACE)
                    node->type = s->types.string;
                return node->type;
            }
            /* Reference argument checking can revisit an already resolved call.
               Its method receiver has already been inserted into the arguments. */
            if (node->type && node->as.call.callee->sym && node->as.call.callee->sym->is_method)
                return node->type;
            ASTNode *core = node->as.call.callee;
            const char *core_name = simple_path_name(core);
            if (core_name && s->in_default && s->cur_owner && !s->cur_receiver) {
                Symbol *method = scope_lookup(scope, core_name);
                if (method && method->is_method && !method->is_static) {
                    Array *type_args = method_type_args(core);
                    ASTNode *receiver = ast_node_new(s->arena, AST_PATH, core->token);
                    receiver->as.path.parts = arena_array_new(s->arena, sizeof(PathSegment));
                    receiver->type = s->cur_owner;
                    receiver->sema.construction_receiver = true;
                    core->kind = AST_MEMBER_ACCESS;
                    core->as.member_access.object = receiver;
                    core->as.member_access.member = core_name;
                    core->as.member_access.is_static = false;
                    core->sema.method_type_args = type_args;
                    core_name = NULL;
                }
            }
            if (core_name && strcmp(core_name, "ref") == 0) {
                PathSegment *part = array_get(core->as.path.parts, 0);
                if (!part->type_args || array_length(part->type_args) != 1 ||
                    array_length(node->as.call.args) != 1) {
                    sema_error(s, node->token, "ref<T>(value) requires one type argument and one value");
                    return node->type = s->types.unknown;
                }
                Type *target = resolve_type_node(s, core, scope);
                ASTNode *value = *(ASTNode **)array_get(node->as.call.args, 0);
                Type *actual = check_expr(s, value, scope);
                if (!target->referent) return node->type = s->types.unknown;
        if (actual != target && actual->kind != TYPE_NULL && actual->kind != TYPE_UNKNOWN &&
            !(target->referent->kind == TYPE_OBJ && type_is_subtype(actual, target->referent))) {
                    if (actual == target->referent && reference_addressable(value))
                        reference_wrap(s, value, true, target);
                    else sema_error(s, value->token,
                        "ref<T>(value) requires a matching reference or addressable storage of the exact target type");
                }
                /* Retain the written type for tooling. The argument already
                   holds the same checked address/copy as a ref binding. */
                Type **parameters = arena_alloc(s->arena, sizeof *parameters);
                parameters[0] = target;
                core->type = type_func(&s->types, parameters, 1, target);
                node->sema.builtin = BUILTIN_REFERENCE;
                return node->type = target;
            }
            if (core_name && strcmp(core_name, "is_owned") == 0) {
                PathSegment *part = array_get(core->as.path.parts, 0);
                if (!part->type_args || array_length(part->type_args) != 1 || array_length(node->as.call.args)) {
                    sema_error(s, node->token, "type ownership query is is_owned<T>()");
                    return node->type = s->types.unknown;
                }
                Type *type = resolve_type_node(s, *(ASTNode **)array_get(part->type_args, 0), scope);
                node->kind = AST_NUMBER_LITERAL;
                memset(&node->as, 0, sizeof node->as);
                node->as.literal.value = type_owns_value(type) ? "1" : "0";
                node->as.literal.len = 1;
                node->token.kind = TOKEN_NUMBER;
                node->sema.policy_constant = true;
                return node->type = s->types.int_type;
            }
            if (core_name && strcmp(core_name, "free") == 0) {
                if (array_length(node->as.call.args) != 1) {
                    sema_error(s, node->token, "free(value) expects one argument");
                } else {
                    ASTNode *argument = *(ASTNode **)array_get(node->as.call.args, 0);
                    Type *value = check_expr(s, argument, scope);
                    if (!type_is_tagged(value)) sema_error(s, argument->token, "free requires a heap value");
                }
                node->sema.builtin = BUILTIN_FREE;
                return node->type = s->types.void_type;
            }
            if (core_name && strcmp(core_name, "malloc") == 0) {
                PathSegment *part = array_get(core->as.path.parts, 0);
                if (!part->type_args || array_length(part->type_args) != 1 || array_length(node->as.call.args)) {
                    sema_error(s, node->token, "manual allocation is malloc<T>()");
                    return node->type = s->types.unknown;
                }
                Type *type = resolve_type_node(s, *(ASTNode **)array_get(part->type_args, 0), scope);
                if (type == s->types.string) {
                    node->sema.builtin = BUILTIN_MALLOC_STRING;
                    node->sema.manual_alloc = true;
                    return node->type = type;
                }
                if (!type_owns_value(type) || (type->kind != TYPE_OBJ && type->kind != TYPE_ARRAY)) {
                    sema_error(s, node->token, "malloc<T>() requires a concrete object or array type");
                    return node->type = s->types.unknown;
                }
                node->kind = type->kind == TYPE_ARRAY ? AST_ARRAY_LITERAL : AST_TABLE_LITERAL;
                memset(&node->as, 0, sizeof node->as);
                if (type->kind == TYPE_ARRAY) {
                    node->as.array.elements = arena_array_new(s->arena, sizeof(ASTNode *));
                    if (type->size) {
                        ASTNode *zero = ast_node_new(s->arena, type_is_tagged(type->base) ? AST_NULL : AST_NUMBER_LITERAL, node->token);
                        if (zero->kind == AST_NUMBER_LITERAL) {
                            zero->token.kind = TOKEN_NUMBER;
                            zero->as.literal.value = "0"; zero->as.literal.len = 1;
                        }
                        ASTNode *count = ast_node_new(s->arena, AST_NUMBER_LITERAL, node->token);
                        count->token.kind = TOKEN_NUMBER;
                        char text[32]; int length = snprintf(text, sizeof text, "%zu", type->size);
                        count->as.literal.value = arena_strndup(s->arena, text, (size_t)length);
                        count->as.literal.len = (size_t)length;
                        node->as.array.repeat = zero; node->as.array.count_expr = count;
                    }
                } else node->as.table.fields = arena_array_new(s->arena, sizeof(ASTNode *));
                node->sema.manual_alloc = true;
                return check_expr_as(s, node, scope, type);
            }
            /* A callee is not a value read: `obj.m(args)` passes the receiver as
               argument 0, so a method callee stays unbound (and an overloaded
               one is picked by the arguments, not reported as ambiguous). */
            s->in_callee++;
            bool builtin = try_array_builtin(s, node, scope);
            s->in_callee--;
            if (builtin) return node->type;



            Array *args = node->as.call.args;
            size_t argc = array_length(args);
            bool audited_borrow = direct_native_borrows(s, node->as.call.callee, scope);
            Type **arg_types = (Type **)arena_alloc(s->arena, sizeof(Type *) * (argc ? argc : 1));
            for (size_t i = 0; i < argc; i++) {
                ASTNode *argument = *(ASTNode **)array_get(args, i);

                    const char *global_name = simple_path_name(argument);
                    Symbol *global = global_name
                        ? (argument->as.path.is_global ? scope_lookup_local(s->global, global_name)
                                                       : scope_lookup(scope, global_name))
                        : NULL;
                    if (global && global->is_global && global->kind == SYM_VALUE &&
                        type_is_tagged(global->type)) {
                        argument->sema.owned_read = true;

                    }
                    if (audited_borrow) {
                        const char *name = simple_path_name(argument);
                        Symbol *source = name && !argument->as.path.is_global
                                             ? scope_lookup(scope, name) : NULL;
                        if (source && !source->is_global) argument->sema.owned_read = true;
                    } else if (!argument->sema.owned_read) {
                        /* A value passed as an argument is borrowed for the
                           call — tentatively. The read stays tracked here and
                           the borrow is proven after all bodies are checked:
                           an argument the callee could retain escapes then. */
                        ASTNode *projection = NULL;
                        local_projection(argument, scope, &projection);
                        const char *name = projection && array_length(projection->as.path.parts)
                            ? ((PathSegment *)array_get(projection->as.path.parts, 0))->name
                            : simple_path_name(argument);
                        Symbol *source = name ? scope_lookup(scope, name) : NULL;
                        if (source && source->kind == SYM_VALUE && !source->is_global &&
                            source->ownership_root && source->def_func == s->cur_func) {
                            argument->sema.owned_read = true;
                            if (projection) projection->sema.owned_read = true;

                        }
                    }
                    arg_types[i] = check_argument_expr(s, argument, scope);

            }

            ASTNode *direct_callee = node->as.call.callee;
            Symbol *direct = direct_callee->kind == AST_PATH ? resolve_path_symbol(direct_callee->as.path.parts, array_length(direct_callee->as.path.parts), scope) : NULL;
            if (direct && direct->native_id >= 0 && direct->type && direct->type->c_variadic) {
                s->in_callee++; check_expr(s, direct_callee, scope); s->in_callee--;
                return c_variadic_call(s, node, direct, scope);
            }
            /* `obj.method(args)`: a static member function whose first
               parameter is the receiver. On a match the receiver is inserted
               as argument 0 (see `try_method_call`). */
            s->in_callee++;
            Type *callee = try_method_call(s, node, scope, arg_types);
            s->in_callee--;
            if (callee) {
                node->as.call.callee->type = callee;
                append_call_defaults(s, node);
                coerce_call_args(s, scope, node->as.call.args, callee);
            } else if (node->as.call.callee->kind == AST_PATH) {
                /* A call through a value member (`obj.member(...)`) resolves via
                   `check_expr` below, which fills the path's symbols so codegen
                   can load the member; only plain and `::` paths go through the
                   overload resolver. */
                Array *cp = node->as.call.callee->as.path.parts;
                size_t cn = array_length(cp);
                bool member_value =
                    cn >= 2 && !((PathSegment *)array_get(cp, cn - 1))->is_static;
                Symbol *pointer_symbol = resolve_path_symbol(cp, cn, scope);
                if (!member_value && !(pointer_symbol && pointer_symbol->type && pointer_symbol->type->kind == TYPE_CFUNC)) {
                    callee = resolve_call_overload(s, node->as.call.callee, args, arg_types, argc, scope);
                    if (callee) {
                        node->as.call.callee->type = callee;
                        append_call_defaults(s, node);
                        Symbol *cs = node->as.call.callee->sym;
                        if (cs) coerce_call_args(s, scope, args, cs->type);
                    }
                }
            }
            if (!callee) {
                s->in_callee++;
                callee = check_expr(s, node->as.call.callee, scope);
                s->in_callee--;
                if (incomplete_value(callee)) { require_value_layout(s, callee, node->token); return node->type = s->types.unknown; }
                if (callee && callee->kind == TYPE_CFUNC) {
                    node->sema.builtin = BUILTIN_CFUNC_CALL;
                    callee = callee->base;
                    coerce_call_args(s, scope, args, callee);
                }
                if (callee && callee->kind == TYPE_FUNC) {
                    if (argc != callee->param_count) {
                        sema_error(s, node->token, "expected %zu argument%s, got %zu",
                                   callee->param_count, callee->param_count == 1 ? "" : "s", argc);
                    }
                    for (size_t i = 0; i < argc; i++) {
                        if (i >= callee->param_count) break;
                        ASTNode *arg = *(ASTNode **)array_get(args, i);
                        if (arg->kind == AST_CONDITIONAL_EXPR) {
                            arg_types[i] = check_expr_as(s, arg, scope, callee->params[i]);
                        } else if (arg->kind == AST_ARRAY_LITERAL && is_packed_agg(callee->params[i])) {
                            coerce_packed_literal(s, arg, callee->params[i]);
                        } else if (arg->kind == AST_ARRAY_LITERAL &&
                                   callee->params[i]->kind == TYPE_ARRAY) {
                            check_expr_as(s, arg, scope, callee->params[i]);
                        } else if (arg->kind == AST_TABLE_LITERAL &&
                                   is_nominal_obj(s, callee->params[i])) {
                            check_expr_as(s, arg, scope, callee->params[i]);
                        } else if (adapt_literal_to(s, arg, callee->params[i])) {
                            /* an integer literal adapted (or was reported) */
                            arg_types[i] = arg->type;
                        } else if (!assignable(s, callee->params[i], arg_types[i])) {
                            char want[64], got[64];
                            type_str(callee->params[i], want, sizeof(want));
                            type_str(arg_types[i], got, sizeof(got));
                            sema_error(s, node->token,
                                       "argument %zu expects '%s', got '%s'", i + 1, want, got);
                        }
                    }
                } else if (callee && callee->kind != TYPE_UNKNOWN) {
                    char got[64];
                    type_str(callee, got, sizeof(got));
                    sema_error(s, node->token, "cannot call a value of type '%s'", got);
                }
            }
            if (callee && callee->kind == TYPE_FUNC) {
                check_consuming_arguments(s, node, callee, scope);

                Symbol *target = node->as.call.callee->sym;
                if (target && is_private_release(s, target->native_id) &&
                    (!target->decl_file || strcmp(target->decl_file, s->diag->file) != 0))
                    sema_error(s, node->token, "unchecked release is private to its prelude unit");
                if (target && target->native_id >= 0 && target->native_id == declaration_find(s, "ob_free") &&
                    argc == 1)
                    check_free_argument(s, *(ASTNode **)array_get(args, 0));

                Symbol *called = node->as.call.callee->sym;
                if (called && !called->is_method && !called->is_static)
                    check_access(s, called, node->as.call.callee->token);
                node->type = callee->ret;
            }
            else if (callee && callee->kind == TYPE_PACKED) {
                if (is_packed_agg(callee) && argc) {
                    if (argc != callee->count) {
                        sema_error(s, node->token, "struct initializer '%s' expects %zu argument%s, got %zu",
                                   callee->qual_name ? callee->qual_name : callee->name, callee->count,
                                   callee->count == 1 ? "" : "s", argc);
                    } else {
                        /* Reuse literal coercion for layout types, privacy,
                           reference fields, nested values and literal narrowing. */
                        ASTNode *fields = ast_node_new(s->arena, AST_ARRAY_LITERAL, node->token);
                        fields->as.array.elements = args;
                        check_expr_as(s, fields, scope, callee);
                    }
                }
                node->type = callee;
            }
            else node->type = s->types.unknown;
            return node->type;
        }

        case AST_INDEX: {
            mark_projection_read(node, scope, false);
            borrow_inline_array(node->as.index.target, scope);
            Type *target = check_expr(s, node->as.index.target, scope);
            target = reference_read(s, node->as.index.target, target);
            Type *idx = check_expr(s, node->as.index.index, scope);
            /* User indexing is an ordinary operator call. Intrinsic arrays and
               packed aggregates keep their existing indexing rules. */
            if (target && target->kind != TYPE_ARRAY && !is_packed_agg(target) &&
                target->members) {
                Array *cands = arena_array_new(s->arena, sizeof(Symbol *));
                collect_scope_symbols(target->members, "[]", cands);
                if (array_length(cands) > 0) {
                    Array *args = arena_array_new(s->arena, sizeof(ASTNode *));
                    ASTNode *recv = node->as.index.target;
                    ASTNode *key = node->as.index.index;
                    array_push(args, &recv);
                    array_push(args, &key);
                    Type *argt[2] = { target, idx };
                    Symbol *ov = pick_overload(s, cands, args, argt, 2,
                                               node->token, "operator", "[]");
                    if (!ov) {
                        char got[64];
                        type_str(idx, got, sizeof(got));
                        sema_error(s, node->token,
                                   "no matching '[]' operator for '%s' and '%s'",
                                   target->name, got);
                        node->type = s->types.unknown;
                        return node->type;
                    }
                    coerce_call_args(s, scope, args, ov->type);
                    ASTNode *call = make_op_call(s, target, "[]", ov, recv, key, node->token);
                    if (!ov->is_static && !ov->is_global && ov->kind == SYM_MEMBER) {
                        /* Use the normal instance-call shape: codegen reads
                           the method and passes its receiver only once. */
                        ASTNode *callee = ast_node_new(s->arena, AST_MEMBER_ACCESS, node->token);
                        callee->as.member_access.object = recv;
                        callee->as.member_access.member = "[]";
                        callee->sym = ov;
                        callee->type = ov->type;
                        call->as.call.callee = callee;
                    }
                    node->kind = AST_CALL;
                    node->as.call = call->as.call;
                    node->type = call->type;
                    return node->type;
                }
            }
            if (idx && idx->kind != TYPE_UNKNOWN && (!is_numeric(idx) || is_float_type(idx))) {
                sema_error(s, node->as.index.index->token, "array index must be an integer");
            }
            if (target && target->packed_fields) {
                sema_error(s, node->token, "mixed struct type '%s' uses named field access", target->name);
                node->type = s->types.unknown;
                return node->type;
            }
            if (is_packed_agg(target)) {
                /* A packed value is inline storage: the index must be a
                   compile-time constant so the byte offset is known. */
                long long ci;
                if (!int_const_value(node->as.index.index, &ci)) {
                    sema_error(s, node->as.index.index->token,
                               "index into struct type '%s' must be a constant", target->name);
                    node->type = s->types.unknown;
                    return node->type;
                }
                if (ci < 0 || (size_t)ci >= target->count) {
                    sema_error(s, node->as.index.index->token,
                               "index %lld is out of range for '%s' (%zu elements)",
                               ci, target->name, target->count);
                    node->type = s->types.unknown;
                    return node->type;
                }
                for (size_t i = 0; target->members && i < array_length(target->members->symbols); i++) {
                    Symbol *alias = *(Symbol **)array_get(target->members->symbols, i);
                    if (!alias->is_static && !alias->is_method && alias->slot == (ptrdiff_t)ci)
                        check_access(s, alias, node->token);
                }
                node->sema.const_index = (long)ci;
                node->sema.has_const_index = true;
                node->type = target->base;
                return node->type;
            }
            if (target && target->kind != TYPE_ARRAY && target->kind != TYPE_UNKNOWN &&
                !is_packed_agg(target)) {
                char got[64];
                type_str(target, got, sizeof(got));
                sema_error(s, node->token, "cannot index a value of type '%s'", got);
            }
            node->type = (target && target->kind == TYPE_ARRAY) ? target->base : s->types.unknown;
            return node->type;
        }

        case AST_CONDITIONAL_EXPR:
            return check_conditional(s, node, scope, NULL);

        case AST_BINARY_EXPR: {
            TokenKind op = node->as.binary.op.kind;
            if (is_comparison(op)) {
                ASTNode *operands[] = {node->as.binary.left, node->as.binary.right};
                for (size_t i = 0; i < 2; i++) {
                    ASTNode *operand = operands[i];
                    const char *name = simple_path_name(operand);
                    Symbol *sym = name && !operand->as.path.is_global
                                      ? scope_lookup(scope, name) : NULL;
                    /* String comparison is built in and cannot retain either operand. */
                    ASTNode *path = NULL;
                    if (sym && !sym->is_global && sym->type == s->types.string) {
                        operand->sema.owned_read = true;
                    } else if (operand->kind == AST_PATH &&
                               operands[1 - i]->kind == AST_STRING_LITERAL &&
                               local_projection(operand, scope, &path) == s->types.string) {
                        path->sema.owned_read = true;
                    }
                }
            }
            if (op == TOKEN_EQUAL_EQUAL || op == TOKEN_BANG_EQUAL) {
                ASTNode *left = node->as.binary.left;
                ASTNode *right = node->as.binary.right;
                /* A null check reads the pointer and cannot call an overload. */
                if (left->kind == AST_PATH && right->kind == AST_NULL)
                    left->sema.owned_read = true;
                if (right->kind == AST_PATH && left->kind == AST_NULL)
                    right->sema.owned_read = true;
            }
            Type *l = check_expr(s, node->as.binary.left, scope);
            Type *r = check_expr(s, node->as.binary.right, scope);
            bool pointer_compare = (op == TOKEN_EQUAL_EQUAL || op == TOKEN_BANG_EQUAL) &&
                (((l->referent || l->kind == TYPE_CFUNC) && (r == l || r->kind == TYPE_NULL)) ||
                 ((r->referent || r->kind == TYPE_CFUNC) && l->kind == TYPE_NULL));
            if (!pointer_compare) {
                l = reference_read(s, node->as.binary.left, l);
                r = reference_read(s, node->as.binary.right, r);
            }
            if (pointer_compare && (type_is_storage_reference(l) || type_is_storage_reference(r) || l->kind == TYPE_CFUNC || r->kind == TYPE_CFUNC)) {
                node->type = s->types.bool_type;
                return node->type;
            }
            /* A literal operand takes the other side's integer type when the
               two are not already compatible (`u + 1`). */
            adapt_operand_literal(s, node->as.binary.left, &l, r);
            adapt_operand_literal(s, node->as.binary.right, &r, l);
            if (is_comparison(op)) {
                /* `null` compares only with tagged values. */
                Type *other = (l->kind == TYPE_NULL) ? r : (r->kind == TYPE_NULL ? l : NULL);
                /* A nominal type may define its own comparison (`::==` and
                   `::<`); the other four operators follow from those two. */
                Symbol *cmp = (l == r && !other) ? comparison_member(l, op) : NULL;
                if (other && other->kind != TYPE_NULL && other->kind != TYPE_UNKNOWN &&
                    !type_is_tagged(other)) {
                    char a[64], b[64];
                    type_str(l, a, sizeof(a));
                    type_str(r, b, sizeof(b));
                    sema_error(s, node->token, "cannot compare '%s' and '%s'", a, b);
                } else if (cmp) {
                    rewrite_comparison(s, node, cmp);
                    return node->type;
                } else if (is_packed_agg(l) || is_packed_agg(r)) {
                    if (l != r) {
                        char a[64], b[64];
                        type_str(l, a, sizeof(a));
                        type_str(r, b, sizeof(b));
                        sema_error(s, node->token, "cannot compare '%s' and '%s'", a, b);
                    } else if (op != TOKEN_EQUAL_EQUAL && op != TOKEN_BANG_EQUAL) {
                        sema_error(s, node->token, "cannot order struct values ('%s')", l->name);
                    }
                } else if (op != TOKEN_EQUAL_EQUAL && op != TOKEN_BANG_EQUAL &&
                           l == r && l->kind == TYPE_OBJ) {
                    /* Equality is identity without `::==`, but there is no
                       ordering to fall back on. */
                    sema_error(s, node->token, "cannot order '%s'; define '::<' for it",
                               l->name ? l->name : "?");
                } else if (l->kind != TYPE_UNKNOWN && r->kind != TYPE_UNKNOWN &&
                           is_numeric(l) && is_numeric(r) &&
                           !is_float_type(l) && !is_float_type(r) &&
                           !int_nests(l, r) && !int_nests(r, l)) {
                    /* Comparisons follow the same rule as arithmetic: a mixed
                        signed/unsigned test must say which domain it means. */
                    char a[64], b[64];
                    type_str(l, a, sizeof(a));
                    type_str(r, b, sizeof(b));
                    sema_error(s, node->token,
                               "cannot compare '%s' and '%s'; convert one side explicitly",
                               a, b);
                }
                node->type = s->types.bool_type;
            } else if (token_is_word(node->as.binary.op, "and") ||
                       token_is_word(node->as.binary.op, "or")) {
                /* Numeric truth tests, boolean result. */
                if (l && l->kind != TYPE_UNKNOWN && !is_numeric(l)) {
                    char got[64];
                    type_str(l, got, sizeof(got));
                    sema_error(s, node->token, "'%.*s' needs integer operands, got '%s'",
                               (int)node->as.binary.op.length, node->as.binary.op.start, got);
                }
                if (r && r->kind != TYPE_UNKNOWN && !is_numeric(r)) {
                    char got[64];
                    type_str(r, got, sizeof(got));
                    sema_error(s, node->token, "'%.*s' needs integer operands, got '%s'",
                               (int)node->as.binary.op.length, node->as.binary.op.start, got);
                }
                node->type = s->types.bool_type;
            } else {
                resolve_binary(s, node, l, r, node->as.binary.op, binary_op_name(op));
            }
            return node->type;
        }

        case AST_UNARY_EXPR: {
            if (node->as.unary.op.kind == TOKEN_STAR && node->type) return node->type;
            Type *t = check_expr(s, node->as.unary.operand, scope);
            if (token_is_word(node->as.unary.op, "ref")) {
                ASTNode *operand = node->as.unary.operand;
                if (!reference_addressable(operand))
                    sema_error(s, operand->token, "ref requires existing addressable storage");
                if (operand->kind == AST_PATH && array_length(operand->sema.syms))
                    (*(Symbol **)array_get(operand->sema.syms, 0))->address_taken = true;
                return node->type = type_reference(&s->types, t);
            }
            if (token_is_word(node->as.unary.op, "move"))
                return node->type = t && t->referent && !type_is_storage_reference(t) ? t->referent : t;
            if (node->as.unary.op.kind == TOKEN_MINUS) {
                /* `byte` is storage and widens to `int` here; an unsigned
                   arithmetic domain has to be converted on purpose. */
                if (t && t->kind != TYPE_UNKNOWN && is_numeric(t) &&
                    !is_float_type(t) && type_is_unsigned(t)) {
                    if (t->size == 1) {
                        t = lookup_builtin(s, "int");
                    } else {
                        char got[64];
                        type_str(t, got, sizeof(got));
                        sema_error(s, node->token,
                                   "cannot negate an unsigned value ('%s'); convert it to a signed type",
                                   got);
                        t = s->types.unknown;
                    }
                }
                node->type = t;
            } else if (node->as.unary.op.kind == TOKEN_TILDE) {
                if (t && t->is_bool) t = s->types.int_type;
                /* `~`: integer operand, the operand's own type (no promotion). */
                if (t && t->kind != TYPE_UNKNOWN && (!is_numeric(t) || is_float_type(t))) {
                    char got[64];
                    type_str(t, got, sizeof(got));
                    sema_error(s, node->token, "'~' needs an integer operand, got '%s'", got);
                    t = s->types.unknown;
                }
                node->type = t;
            } else if (token_is_word(node->as.unary.op, "not")) {
                /* `not`: numeric truth test, boolean result. */
                if (t && t->kind != TYPE_UNKNOWN && !is_numeric(t)) {
                    char got[64];
                    type_str(t, got, sizeof(got));
                    sema_error(s, node->token, "'not' needs an integer operand, got '%s'", got);
                }
                node->type = s->types.bool_type;
            } else {
                /* The parser only makes `+`, `-`, `~` and `not`; never let
                   anything else quietly act like `not`. */
                sema_error(s, node->token, "unknown unary operator");
                node->type = s->types.unknown;
            }
            return node->type;
        }

        case AST_TABLE_LITERAL:
            /* A `{}` literal gets its own structural type, so its members are
               known wherever it appears (a return value, an argument, a local). */
            if (!node->type) {
                node->type = type_obj(&s->types, "obj");
                node->type->generic_object = true;
                collect_table_members(s, node, node->type, scope);
            }
            node->sema.generic_object_literal = node->type->generic_object;
            check_table(s, node, node->type, scope, false);
            return node->type;

        case AST_ARRAY_LITERAL: {
            /* A literal with no expected type is growable (`T[]`); a fixed
               length comes from the expected type (see `coerce_array_literal`). */
            if (node->as.array.repeat) {
                /* `[expr; n]`: n copies of expr, evaluating expr once. A
                   constant count is known here; a runtime one makes a
                   growable `T[]` holding n copies (n < 0 is a runtime
                   error). */
                Type *et = check_expr(s, node->as.array.repeat, scope);
                Type *ct = check_expr(s, node->as.array.count_expr, scope);
                long long n;
                if (int_const_value(node->as.array.count_expr, &n)) {
                    if (n < 0) {
                        sema_error(s, node->token, "a repeat count cannot be negative");
                    } else {
                        node->sema.count = (size_t)n;
                        node->sema.count_const = true;
                    }
                } else if (!assignable(s, s->types.int_type, ct)) {
                    sema_error(s, node->token, "a repeat count must be an integer");
                }
                if (!node->sema.count_const || node->sema.count != 0)
                    record_borrow_escape(s, node->as.array.repeat, scope, true);
                node->type = type_array(&s->types, et, 0);
                return node->type;
            }
            Array *elems = node->as.array.elements;
            size_t n = array_length(elems);
            Type *elem = s->types.unknown;
            for (size_t i = 0; i < n; i++) {
                ASTNode *element = *(ASTNode **)array_get(elems, i);
                Type *et = check_expr(s, element, scope);
                record_borrow_escape(s, element, scope, true);
                if (i == 0) { elem = et; continue; }
                if (elem == et) continue;
                if (assignable(s, elem, et)) continue;               /* et fits elem */
                if (assignable(s, et, elem)) { elem = et; continue; } /* widen */
                sema_error(s, node->token, "array elements have mixed types");
            }
            node->type = type_array(&s->types, elem, 0);
            return node->type;
        }

        case AST_FUNC_LITERAL:
            check_func_body(s, node, scope);
            return node->type;

        case AST_EXTERN_DEF:
            /* Signature was built in phase A; nothing to check in the body. */
            return node->type ? node->type : s->types.unknown;

        case AST_EXTERN_BLOCK:
            sema_error(s, node->token, "extern blocks must be at the top level of a file");
            return node->type = s->types.unknown;

        case AST_USE:
            /* A literal element slot parses statements (`parse_primary`), so a
               `use` can land in expression position; it is never loaded. */
            sema_error(s, node->token, "'use' must be at the top level of a file");
            node->type = s->types.unknown;
            return node->type;

        default:
            node->type = s->types.unknown;
            return node->type;
    }
}

static void check_reference_assignment(Sema *s, ASTNode *stmt, ASTNode *value,
                                       Type *reference, Scope *scope) {
    Type *rhs = check_expr(s, value, scope);
    if (rhs != reference && rhs->kind != TYPE_NULL) {
        Type *pointee = reference->referent;
        if (pointee->kind == TYPE_VOID || (pointee->referent && rhs != pointee))
            sema_error(s, value->token, "reference assignment requires its reference type or its immediate target type");
        else {
            rhs = check_expr_as(s, value, scope, pointee);
            if (!assignable(s, pointee, rhs))
                sema_error(s, value->token, "incompatible reference target assignment");
        }
        stmt->sema.reference_store = true;
    }
    stmt->type = reference;
}

/* `target.member = value` (a value target) or `Type::member = value` (a type
   target). Kept separate so a rewritten bare sibling write can reuse it. */
static void check_member_assign(Sema *s, ASTNode *node, Scope *scope) {
    ASTNode *target = node->as.member_assign.target;
    const char *member = node->as.member_assign.member;
    Type *owner = NULL;
    /* A `::` target names the owner type (`T::m = v`); any other target is a
       value — a path like `v.m = x` or an expression — whose type is the
       owner. A value target must resolve as a value: a local or parameter of
       the same name as a type is still that local, and codegen needs the
       target's own storage, not the type's. */
    if (target && target->kind == AST_PATH &&
        (node->as.member_assign.is_static || node->as.member_assign.is_declaration)) {
        owner = resolve_path(s, target, scope);
    } else if (target) {
        const char *name = simple_path_name(target);
        Symbol *receiver = name && !target->as.path.is_global ? scope_lookup(scope, name) : NULL;
        Type *type = receiver ? receiver->type : NULL;
        Symbol *field = type && type->kind == TYPE_OBJ && type->members
                            ? scope_lookup_local(type->members, member) : NULL;
        if (field && receiver && !receiver->is_global && field->kind == SYM_MEMBER && !field->is_static &&
            field->type && field->type->kind != TYPE_UNKNOWN && !type_is_tagged(field->type)) {
            target->sema.owned_read = true;
            if (receiver->borrow_owner) {
                node->sema.exclusive_borrow = receiver;
                node->sema.mutated_slots = receiver->ownership_root;
            }
        }
        if (field && field->kind == SYM_MEMBER && !field->is_static && type_is_tagged(field->type)) {
            node->sema.mutated_slots = mark_slot_mutation(s, target, scope, TYPE_OBJ);
            if (node->sema.mutated_slots)
                node->sema.mutated_slots->ownership_destructive_store = true;
        }
        owner = check_expr(s, target, scope);
    }

    /* Resolve the member symbol so codegen knows its slot. The collect phase
       already picked one for top-level statements (important for overloaded
       function members); only resolve when it did not. */
    if (node->as.member_assign.is_declaration && !node->sym && owner && owner->kind != TYPE_UNKNOWN)
        collect_member_assign(s, node, owner, scope);
    Symbol *msym = node->sym;
    if (!msym && owner && owner->members)
        msym = scope_lookup_local(owner->members, member);
    if (msym && msym->type && msym->type->kind == TYPE_ARRAY &&
        !node->as.member_assign.is_declaration) {
        /* Storing a fresh empty array into a field that starts `null` (or
           without one) *creates* the field's stable storage; it is not a
           replacement that would invalidate transfers through the field. */
        ASTNode *mval = node->as.member_assign.value;
        bool creation = !empty_array_field(msym) && mval &&
                        mval->kind == AST_ARRAY_LITERAL &&
                        !mval->as.array.repeat && !array_length(mval->as.array.elements);
        if (!creation) msym->field_replaced = true;
    }
    if (msym) node->sym = msym;
    if (!node->as.member_assign.is_declaration) check_access(s, msym, node->as.member_assign.member_tok.length ? node->as.member_assign.member_tok : node->token);
    if (msym && msym->type && msym->type->kind == TYPE_FUNC &&
        !node->as.member_assign.is_declaration)
        msym->function_reassigned = true;
    if (node->sema.exclusive_borrow) {
        Symbol *via = node->sema.exclusive_borrow;
        if (via->borrowed_path) {
            /* A checked write through the borrow mutates the part it names;
               a whole-root borrow (no field) stays a wildcard. */
            node->sema.mutated_field = NULL;
        } else {
            node->sema.mutated_field = via->borrowed_slot_owner ? NULL : msym;
        }
    } else if (node->sema.mutated_slots) {
        node->sema.mutated_field = msym;
    }
    if (msym && (msym->has_const || msym->is_enum_item)) {
        sema_error(s, node->token, "cannot assign to '%s', which is an enum item", member);
        return;
    }

    Type *mt = msym ? msym->type : NULL;
    if (type_is_storage_reference(mt)) {
        check_reference_assignment(s, node, node->as.member_assign.value, mt, scope);
        return;
    }
    /* The value may be a member function literal: its receiver is a parameter
       of the owner type, and its body can use siblings. Only a *literal* takes
       the target's type as its owner — a bare name in the value still means
       the enclosing object's member (`go.update = update`). */
    Type *saved_owner = s->cur_owner;
    Type *saved_access = s->access_owner;
    if (node->as.member_assign.is_declaration && owner) s->access_owner = owner;
    if (owner && node->as.member_assign.value &&
        node->as.member_assign.value->kind == AST_FUNC_LITERAL)
        s->cur_owner = owner;
    Type *vt = check_slot_input(s, node->as.member_assign.value, scope, mt,
                                node->sema.mutated_slots, true);
    s->cur_owner = saved_owner;
    s->access_owner = saved_access;
    node->type = vt;

    if (is_packed_agg(owner)) {
        if (!msym) {
            sema_error(s, node->token, "type '%s' has no member '%s'", owner->name, member);
        } else if (!assignable(s, mt, vt)) {
            char want[64], got[64];
            type_str(mt, want, sizeof(want));
            type_str(vt, got, sizeof(got));
            sema_error(s, node->token, "cannot assign '%s' to '%s'", got, want);
        }
        return;
    }

    if (owner && owner->kind != TYPE_UNKNOWN && !msym) {
        sema_error(s, node->token, "type '%s' has no member '%s'", owner->name, member);
        return;
    }

    /* The value must fit the member it is written to. Without this a method
       value assigned to a plain function slot (`go.update = update`) compiled
       and then crashed at the call. */
    if (msym && mt && vt && mt->kind != TYPE_UNKNOWN && vt->kind != TYPE_UNKNOWN &&
        !assignable(s, mt, vt)) {
        char want[64], got[64];
        type_str(mt, want, sizeof(want));
        type_str(vt, got, sizeof(got));
        sema_error(s, node->token, "cannot assign '%s' to '%s'", got, want);
        return;
    }

    if (owner) refine_member(owner, member, vt);
}

/* A case value (or a range bound) must be assignable to the switch value. */
/* A case value must fit the switch value's type. An integer literal takes that
   type where the value fits, the same way `byte b = 65` does — so a byte/uint
   switch is written `case 1`, and a range bound stays a plain constant. */
static void check_case_type(Sema *s, Type *st, ASTNode *v, Type *vt) {
    if (st && st->kind != TYPE_UNKNOWN && vt && vt->kind != TYPE_UNKNOWN &&
        !assignable(s, st, vt)) {
        if (adapt_literal_to(s, v, st)) return;   /* adapted, or reported */
        char want[64], got[64];
        type_str(st, want, sizeof(want));
        type_str(vt, got, sizeof(got));
        sema_error(s, v->token, "case has type '%s', but the switch value is '%s'",
                   got, want);
    }
}

/* A range needs an ordered integral value: an integer kind, or an enum of
   one. Unknown is allowed through (another error explains it). */
static bool range_switch_kind(Type *t) {
    if (!t || t->kind == TYPE_UNKNOWN) return true;
    if (t->kind == TYPE_ENUM) t = t->base;
    if (t && t->kind == TYPE_UNKNOWN) return true;
    if (!t || t->kind != TYPE_PACKED || t->count > 0) return false;
    return !t->is_float;
}

/* True when every item of an enum is covered by an unguarded case — an item
   value, or a constant range containing the item's value — so no value can
   fall through. `missing` receives the first uncovered item otherwise. */
static bool enum_cases_cover(Type *et, Array *cases, Symbol **missing) {
    if (missing) *missing = NULL;
    if (!et || !et->members) return false;
    Array *syms = et->members->symbols;
    for (size_t i = 0; i < array_length(syms); i++) {
        Symbol *item = *(Symbol **)array_get(syms, i);
        if (!item || !item->is_enum_item) continue;
        bool covered = false;
        if (item->has_const) {
            for (size_t j = 0; j < array_length(cases) && !covered; j++) {
                ASTNode *c = *(ASTNode **)array_get(cases, j);
                if (c->as.case_stmt.guard) continue;   /* a guard may fail */
                long long lo;
                if (!int_const_value(c->as.case_stmt.value, &lo)) continue;
                if (c->as.case_stmt.range_hi) {
                    long long hi;
                    if (!int_const_value(c->as.case_stmt.range_hi, &hi)) continue;
                    covered = lo <= item->const_value && item->const_value < hi;
                } else {
                    covered = lo == item->const_value;
                }
            }
        }
        if (!covered) {
            if (missing) *missing = item;
            return false;
        }
    }
    return true;
}

static bool in_ownership_block(Sema *s, Scope *scope) {
    return s->func_depth > 0 && scope == s->ownership_scope;
}

static ASTNode *named_heap_function(Symbol *sym) {
    if (!sym || !sym->type || sym->type->kind != TYPE_FUNC ||
        !type_is_tagged(sym->type->ret) || !sym->decl) {
        return NULL;
    }
    if (!(sym->is_global && sym->kind == SYM_FUNC) &&
        !(sym->kind == SYM_MEMBER && (sym->is_method || sym->is_static))) return NULL;
    ASTNode *decl = sym->decl;
    ASTNode *fn = NULL;
    if (decl->kind == AST_ASSIGN && decl->as.assign.is_declaration)
        fn = decl->as.assign.value;
    else if (decl->kind == AST_MEMBER_ASSIGN && decl->as.member_assign.is_declaration)
        fn = decl->as.member_assign.value;
    return fn && fn->kind == AST_FUNC_LITERAL ? fn : NULL;
}

/* These produce a fresh outer allocation or a program constant. Contained
   references have separate lifetimes. */
static bool creates_heap_value(Sema *s, ASTNode *value) {
    if (value && value->kind == AST_BINARY_EXPR && value->type &&
        value->type->kind == TYPE_STRING && value->as.binary.op.kind == TOKEN_PLUS)
        return true;
    if (value && value->kind == AST_CONDITIONAL_EXPR && type_is_tagged(value->type)) {
        ASTNode *yes = value->as.conditional.then_expr;
        ASTNode *no = value->as.conditional.else_expr;
        return (shared_slot_value(yes) || creates_heap_value(s, yes)) &&
               (shared_slot_value(no) || creates_heap_value(s, no));
    }
    if (value && value->kind == AST_CALL && type_is_tagged(value->type)) {
        Symbol *callee = value->as.call.callee->sym;
        if (owned_call_result(value) || (callee && declaration_owns(s, callee->native_id)))
            return true;
    }
    return value && type_is_tagged(value->type) &&
           (value->kind == AST_INTERPOLATED_STRING || value->kind == AST_ARRAY_LITERAL ||
            value->kind == AST_TABLE_LITERAL || value->kind == AST_FUNC_LITERAL ||
            value->sema.bound_method);
}

static Symbol *checked_projection_base(ASTNode *value) {
    while (value) {
        switch (value->kind) {
            case AST_CALL:
                return value->sema.borrowed_receiver;
            case AST_PATH:
                if (value->as.path.is_global || !array_length(value->sema.syms)) return NULL;
                for (size_t i = 1; i < array_length(value->as.path.parts); i++) {
                    PathSegment *part = array_get(value->as.path.parts, i);
                    if (part->is_static) return NULL;
                }
                return *(Symbol **)array_get(value->sema.syms, 0);
            case AST_INDEX:
                if (!value->as.index.target || !value->as.index.target->type ||
                    value->as.index.target->type->kind != TYPE_ARRAY) return NULL;
                value = value->as.index.target;
                break;
            case AST_MEMBER_ACCESS:
                if (value->as.member_access.is_static) return NULL;
                value = value->as.member_access.object;
                break;
            default:
                return NULL;
        }
    }
    return NULL;
}




/* A branch-join of the roots a computed alias can borrow from: each entry is
   the interned path of one branch's projection. */


static bool borrows_parameter(ASTNode *value) {
    (void)value; return false;
}



static void track_local_ownership(Sema *s, Scope *scope, Symbol *sym, ASTNode *value,
                                  ASTNode *alias_path) {
    (void)s; (void)scope; (void)sym; (void)value; (void)alias_path;
}



static void track_global_owner(Sema *s, Symbol *sym, ASTNode *value) {
    (void)s; (void)sym; (void)value;
}

static void mark_global_alias_read(Sema *s, Scope *scope, ASTNode *value) {
    const char *name = simple_path_name(value);
    if (scope != s->global || !name) return;
    Symbol *source = scope_lookup_local(s->global, name);
    Symbol *root = source && source->is_global ? source->ownership_root : NULL;
    if (root && root->type && !root->type->generic_object && !root->global_ownership_escapes)
        value->sema.owned_read = true;
}

/* Move initializers name an owner without creating a borrow. Exact-scope
   lookup keeps moves unconditional within that block, even inside loops. */


static void check_free_argument(Sema *s, ASTNode *value) {
    (void)s; (void)value;
}




/* Inspect the captures of a closure when the closure itself reaches an
   escape point. Local uses of the same closure can still borrow. */


static void record_borrow_escape(Sema *s, ASTNode *value, Scope *scope, bool store) {
    (void)s; (void)value; (void)scope; (void)store;
}













static Type *check_slot_input(Sema *s, ASTNode *value, Scope *scope, Type *type,
                              Symbol *target, bool allow_global_source) {
    (void)target; (void)allow_global_source; return check_expr_as(s, value, scope, type);
}

static Type *check_owned_field_input(Sema *s, ASTNode **value, Scope *scope, Type *type,
                                     bool require, bool *transferred) {
    (void)require; if (transferred) *transferred = type_owns_value(type); return check_expr_as(s, *value, scope, type);
}

static void check_consuming_arguments(Sema *s, ASTNode *call, Type *signature, Scope *scope) {
    (void)s; (void)call; (void)signature; (void)scope;
}

static void check_stmt(Sema *s, ASTNode *node, Scope *scope) {
    if (node) node->sema.access_owner = s->access_owner;
    if (node && node->is_private && node->kind != AST_MEMBER_ASSIGN &&
        node->kind != AST_TYPE_DEF && node->kind != AST_PACKED_DEF && node->kind != AST_ENUM_DEF)
        sema_error(s, node->token, "private declarations require a named type or struct owner");
    if (!node) return;

    if (node->kind == AST_BIND) {
        qualify_receiver_expr(s, node->as.bind.value, scope);
    } else if (node->kind == AST_RETURN) {
        qualify_receiver_expr(s, node->as.ret.value, scope);
    } else if (node->kind == AST_ASSIGN) {
        ASTNode *target = node->as.assign.target;
        ASTNode *value = node->as.assign.value;
        qualify_receiver_expr(s, value, scope);
        if (!node->as.assign.is_declaration) {
            qualify_receiver_expr(s, target, scope);
            if (target && target->kind == AST_PATH && array_length(target->as.path.parts) > 1) {
                size_t n = array_length(target->as.path.parts);
                PathSegment last = *(PathSegment *)array_get(target->as.path.parts, n - 1);
                ASTNode *prefix = path_prefix(s, target, n - 1);
                memset(&node->as, 0, sizeof node->as);
                node->kind = AST_MEMBER_ASSIGN;
                node->as.member_assign.target = prefix;
                node->as.member_assign.member = last.name;
                node->as.member_assign.member_tok = last.tok;
                node->as.member_assign.value = value;
                node->as.member_assign.is_static = last.is_static;
                node->sym = NULL;
            }
        }
    } else if (node->kind == AST_COMPOUND_ASSIGN) {
        qualify_receiver_expr(s, node->as.compound.target, scope);
        qualify_receiver_expr(s, node->as.compound.value, scope);
    } else if (node->kind == AST_MEMBER_ASSIGN && !node->as.member_assign.is_declaration) {
        qualify_receiver_expr(s, node->as.member_assign.target, scope);
        qualify_receiver_expr(s, node->as.member_assign.value, scope);
    }

    switch (node->kind) {
        case AST_USE:
            /* Imports are loaded by scanning a program's top-level statements
               (`collect_types`), so a `use` anywhere else — a block, an
               `if`/`while`/`for` body, the `for` header — would be dropped. */
            if (scope != s->global)
                sema_error(s, node->token, "'use' must be at the top level of a file");
            break;

        case AST_TYPE_DEF:
            /* Types are collected from a program's top-level statements
               (`collect_types`), so one declared in a block would be dropped. */
            if (scope != s->global) {
                sema_error(s, node->token,
                           "a type must be declared at the top level of a file");
                break;
            }
            /* A template has no members; its instances are checked on use. */
            if (!node->type || !node->type->is_template)
                  check_type_body(s, node->type);
            break;

        case AST_PACKED_DEF: {
            if (scope != s->global) {
                sema_error(s, node->token, "a struct must be declared at the top level of a file");
                break;
            }
            ASTNode *body = node->as.packed_def.body;
            Type *saved_access = s->access_owner;
            Type *saved_owner = s->cur_owner;
            s->access_owner = s->cur_owner = node->type;
            if (body) {
                for (size_t i = 0; i < array_length(body->as.table.fields); i++) {
                    ASTNode *field = *(ASTNode **)array_get(body->as.table.fields, i);
                    if (field->kind == AST_MEMBER_ASSIGN && field->as.member_assign.is_static)
                        check_static_initializer(s, field, node->type, scope);
                }
            }
            s->access_owner = saved_access;
            s->cur_owner = saved_owner;
            break;
        }
        case AST_EXTERN_BLOCK:
            if (scope != s->global) {
                sema_error(s, node->token, "extern blocks must be at the top level of a file");
                break;
            } else {
                Scope *saved = s->global;
                if (node->as.extern_block.name) {
                    if (!node->type) break;
                    s->global = node->type->members;
                }
                for (size_t i = 0; i < array_length(node->as.extern_block.declarations); i++)
                    check_stmt(s, *(ASTNode **)array_get(node->as.extern_block.declarations, i), s->global);
                s->global = saved;
            }
            break;
        case AST_ENUM_DEF:
        case AST_EXTERN_DEF:
            /* The same: `collect_types` only walks the top level, so a
               declaration here would be dropped without a word. */
            if (scope != s->global)
                sema_error(s, node->token,
                           "'%s' must be at the top level of a file",
                           node->kind == AST_PACKED_DEF ? "struct"
                           : node->kind == AST_ENUM_DEF ? "enum" : "extern");
            break;

        case AST_BIND: {
            /* An untyped bind (`local name = value`) takes the value's type. */
            Type *declared = node->as.bind.type
                                 ? resolve_type_node(s, node->as.bind.type, scope)
                                 : NULL;
            ASTNode *alias_path = NULL;
            if (in_ownership_block(s, scope))
                alias_path = mark_projection_read(node->as.bind.value, scope, true);
            mark_global_alias_read(s, scope, node->as.bind.value);
            Type *vt = check_expr_as(s, node->as.bind.value, scope, declared);
            if (declared == s->types.object && node->as.bind.value &&
                node->as.bind.value->sema.generic_object_literal)
                declared = vt;
            if (is_void_type(vt)) {
                /* `void` is not a value; recover as unknown so the name can be
                   used below without a cascade of errors. */
                Token at = node->as.bind.value ? node->as.bind.value->token : node->token;
                sema_error(s, at, "cannot bind a value of type 'void'");
                declared = s->types.unknown;
            } else if (!declared) {
                declared = vt;
                if (null_inferred(declared))
                    sema_error(s, node->token,
                               "cannot infer a type from 'null'; write 'Type name = null'");
            } else if (!assignable(s, declared, vt)) {
                char want[64], got[64];
                type_str(declared, want, sizeof(want));
                type_str(vt, got, sizeof(got));
                Token at = node->as.bind.value ? node->as.bind.value->token : node->token;
                sema_error(s, at, "cannot bind '%s' to '%s'", got, want);
            }
            node->type = declared;
            if (strcmp(node->as.bind.name, "self") == 0)
                sema_error(s, node->token, "'self' is reserved for the instance receiver");
            if (lookup_type_name_own_unit(s, scope, node->as.bind.name))
                sema_error(s, node->token,
                           "cannot reuse the type name '%s' as a variable", node->as.bind.name);

            /* `local` declares in the current block scope; a plain bind at
               file scope is a global, and inside a function a local. */
            Scope *bscope = scope;
            Symbol *bsym = node->sym;   /* set by `collect_defs` for a file-scope declaration */
            if (!bsym && scope_lookup_local(bscope, node->as.bind.name))
                sema_error(s, node->token, "'%s' is already declared in this scope", node->as.bind.name);
            if (!bsym) bsym = define_value(s, bscope, node->as.bind.name, declared,
                                           node->token);
            if (bsym) {
                bsym->decl = node;
                if (bsym->type == s->types.object && declared->generic_object)
                    bsym->type = declared;
            }
            if (bsym && scope == s->global) {
                bsym->is_global = true;
                bsym->def_func = -1;
            }
            node->sym = bsym;
            track_local_ownership(s, scope, bsym, node->as.bind.value, alias_path);
            track_global_owner(s, bsym, node->as.bind.value);
            break;
        }

        case AST_ASSIGN: {
            if (node->as.assign.value && node->as.assign.value->kind == AST_FUNC_LITERAL &&
                node->as.assign.value->as.func.type_params) {
                node->type = node->sym ? node->sym->type : s->types.unknown;
                break;
            }
            ASTNode *target = node->as.assign.target;
            ASTNode *value = node->as.assign.value;

            /* `v[i] = value` on a packed value stores one element. */
            if (target && target->kind == AST_INDEX) {
                ASTNode *receiver = target->as.index.target;
                const char *array_name = simple_path_name(receiver);
                Symbol *array = array_name && !receiver->as.path.is_global
                                    ? scope_lookup(scope, array_name) : NULL;
                if (array && array->type && array->type->kind == TYPE_ARRAY &&
                    type_is_tagged(array->type->base))
                    node->sema.mutated_slots = mark_slot_mutation(s, receiver, scope, TYPE_ARRAY);
                if (node->sema.mutated_slots)
                    node->sema.mutated_slots->ownership_destructive_store = true;
                Type *tt = check_expr(s, target, scope);
                if (target->kind == AST_CALL) {
                    sema_error(s, target->token, "cannot assign through a read-only '[]' overload");
                    check_expr(s, value, scope);
                    node->type = tt;
                    break;
                }
                if (type_is_storage_reference(tt)) {
                    check_reference_assignment(s, node, value, tt, scope);
                    break;
                }
                Symbol *field_root = NULL;
                Symbol *field = owned_array_field_of(s, receiver, scope, &field_root);
                bool receiver_field = field && field_root == s->cur_receiver;
                bool require = receiver_field && field->owns_array_field;
                bool is_transfer = field && ( value->kind == AST_CALL || require);
                Type *vt;
                if (is_transfer) {
                    bool transferred = false;
                    vt = check_owned_field_input(s, &node->as.assign.value, scope, tt,
                                                 require, &transferred);
                    value = node->as.assign.value;
                    if (transferred || require) {
                        require_owned_array_field(s, node, field);
                        if (type_is_tagged(tt) && receiver_field) {
                            record_receiver_write(s, field);
                            node->sema.mutated_slots = s->cur_receiver;
                            node->sema.mutated_field = field;
                        }
                    }
                } else {
                    vt = check_slot_input(s, value, scope, tt,
                                          field ? field_root : node->sema.mutated_slots, false);
                    if (field && type_is_tagged(tt) && owned_slot_value(s, value)) {
                        require_owned_array_field(s, node, field);
                        if (receiver_field) {
                            record_receiver_write(s, field);
                            node->sema.mutated_slots = s->cur_receiver;
                            node->sema.mutated_field = field;
                        }
                    }
                }
                Symbol *root = node->sema.mutated_slots;
                if (root && root->owns_array_slots && !check_array_slot_source(s, root, value))
                    root->owns_array_slots = false;
                if (tt && tt->kind != TYPE_UNKNOWN && !assignable(s, tt, vt)) {
                    char want[64], got[64];
                    type_str(tt, want, sizeof(want));
                    type_str(vt, got, sizeof(got));
                    sema_error(s, value ? value->token : node->token,
                               "cannot assign '%s' to '%s'", got, want);
                }
                node->type = tt;
                break;
            }

            const char *name = simple_path_name(target);
            if (!name) {
                /* `null = 5`, `1 = 2`, ... — not an lvalue. */
                sema_error(s, node->token, "cannot assign to this expression");
                node->type = check_expr(s, value, scope);
                break;
            }
            /* `$name` is always the global; a bare name inside a function never
               reaches one (globals are written `$name`). */
            bool global_ref = target->kind == AST_PATH && target->as.path.is_global;
            bool declaration = node->as.assign.is_declaration;
            if (declaration && strcmp(name, "self") == 0)
                sema_error(s, target->token, "'self' is reserved for the instance receiver");
            Symbol *sym = node->sym ? node->sym : (global_ref ? scope_lookup_local(s->global, name)
                                     : declaration ? scope_lookup_local(scope, name) : lookup_value_name(s, scope, name));
            if (declaration && sym && sym != node->sym) {
                sema_error(s, target->token, "'%s' is already declared in this scope", name);
            }
            if (!global_ref && sym && s->func_depth > 0 && sym->is_global && !declaration) {
                sema_error(s, target->token, "'%s' is a global; inside a function write it as '$%s'", name, name);
            }
            ASTNode *alias_path = declaration && in_ownership_block(s, scope)
                                      ? mark_projection_read(value, scope, true) : NULL;
            if (declaration) mark_global_alias_read(s, scope, value);
            Type *expect = sym && sym->kind == SYM_VALUE ? sym->type : NULL;
            if (!declaration && type_is_storage_reference(expect)) {
                Type *rhs = check_expr(s, value, scope);
                target->type = expect; target->sym = sym; node->sym = sym;
                if (rhs != expect && rhs->kind != TYPE_NULL) {
                    Type *pointee = expect->referent;
                    if (pointee->kind == TYPE_VOID ||
                        (pointee->referent && rhs != pointee))
                        sema_error(s, value->token, "reference assignment requires its reference type or its immediate target type");
                    else {
                        rhs = check_expr_as(s, value, scope, pointee);
                        if (!assignable(s, pointee, rhs))
                            sema_error(s, value->token, "incompatible reference target assignment");
                    }
                    node->sema.reference_store = true;
                }
                node->type = expect;
                break;
            }
            Type *vt = !declaration && sym && sym->is_global && sym->kind == SYM_VALUE
                           ? check_slot_input(s, value, scope, expect, sym, false)
                           : check_expr_as(s, value, scope, expect);
            if (!declaration) record_borrow_escape(s, value, scope, true);
            if (!declaration && sym && borrows_parameter(value)) {
                if (sym->is_global)
                    sema_error(s, value->token,
                               "saving a borrowed parameter in a global requires an ownership-taking parameter");
                else
                    sym->borrowed_parameter_value = true;
            }
            if (is_void_type(vt)) {
                /* `void` is not a value: there is nothing to store. Recover as
                   unknown so the target stays usable. */
                sema_error(s, value ? value->token : node->token,
                           "cannot assign a value of type 'void'");
                vt = s->types.unknown;
            }
            if (sym && sym->kind == SYM_TYPE) {
                sema_error(s, node->token, "cannot assign to type '%s'", name);
                node->type = vt;
                break;
            }
            if (sym) {
                if (!declaration && sym->is_global) {
                    sym->global_lifetime_dynamic = true;
                    sym->global_written_from_function |= s->func_depth > 0;
                    node->sema.mutated_slots = sym->ownership_root;
                }
                if (!declaration && (named_heap_function(sym) || sym->callback_literal ||
                                     (sym->type && sym->type->kind == TYPE_FUNC)))
                    sym->function_reassigned = true;
                if (!declaration) sym->binding_reassigned = true;
                if (!declaration && !sym->is_global) ownership_escape_site(s, sym, target->token);
                if (sym->type && sym->type->kind == TYPE_UNKNOWN) {
                    /* The symbol had no type yet, so it is being inferred from
                       this value — which `null` alone cannot supply. */
                    sym->type = vt;
                    if (null_inferred(vt))
                        sema_error(s, node->token,
                                   "cannot infer a type from 'null'; write 'Type name = null'");
                }
                if ((sym->kind == SYM_VALUE || (sym->kind == SYM_FUNC && !declaration)) &&
                    !assignable(s, sym->type, vt)) {
                    char want[64], got[64];
                    type_str(sym->type, want, sizeof(want));
                    type_str(vt, got, sizeof(got));
                    Token at = value ? value->token : node->token;
                    sema_error(s, at, "cannot assign '%s' to '%s'", got, want);
                }
                node->as.assign.target->type = sym->type;
                /* The write is a reference to the symbol it writes; tooling
                   (hover, definition) reads the target's own symbol. */
                node->as.assign.target->sym = sym;
                node->sym = sym;
            } else if (name) {
                if (!declaration) {
                    sema_error(s, target->token, "unknown binding '%s'; use ':=' to declare it", name);
                    node->type = s->types.unknown;
                    break;
                }
                bool at_global = scope == s->global;
                Scope *def_scope = scope;
                Symbol *ns = define_value(s, def_scope, name, vt, target->token);
                if (ns) ns->decl = node;
                if (ns && at_global) {
                    ns->is_global = true;
                    ns->def_func = -1;
                }
                node->sym = ns;
                track_local_ownership(s, scope, ns, value, alias_path);
                node->as.assign.target->type = vt;
                node->as.assign.target->sym = ns;
                if (null_inferred(vt))
                    sema_error(s, node->token,
                               "cannot infer a type from 'null'; write 'Type name = null'");
            }
            if (name && is_captured(s, node->sym))
                sema_error(s, node->token,
                           "cannot assign to captured '%s' (closures capture by value)", name);
            if (declaration && node->sym) {
                if (!node->sym->decl) node->sym->decl = node;
                track_global_owner(s, node->sym, value);
            }
            node->type = vt;
            break;
        }

        case AST_COMPOUND_ASSIGN: {
            ASTNode *target = node->as.compound.target;
            ASTNode *value = node->as.compound.value;
            Token op = node->as.compound.op;
            const char *opname = compound_op_name(op.kind);

            bool indexed = target && target->kind == AST_INDEX;
            Type *tt = check_expr(s, target, scope);
            if (simple_path_name(target) && array_length(target->sema.syms)) {
                Symbol *first = *(Symbol **)array_get(target->sema.syms, 0);
                first->binding_reassigned = true;
                ownership_escape_site(s, first, target->token);
            }
            if (indexed && target->kind == AST_CALL) {
                sema_error(s, target->token, "cannot assign through a read-only '[]' overload");
                check_expr(s, value, scope);
                node->type = tt;
                break;
            }
            Type *reference_target = type_is_storage_reference(tt) ? tt : NULL;
            ASTNode *reference_lvalue = NULL;
            if (reference_target) {
                reference_lvalue = arena_alloc(s->arena, sizeof *reference_lvalue);
                *reference_lvalue = *target;
            }
            Type *vt = check_expr(s, value, scope);
            tt = reference_read(s, target, tt);
            vt = reference_read(s, value, vt);
            /* `u += 1`: a literal value takes the target's integer type. */
            adapt_operand_literal(s, value, &vt, tt);

            const char *cname = simple_path_name(target);
            if (cname && is_captured(s, target->sym))
                sema_error(s, target->token,
                           "cannot assign to captured '%s' (closures capture by value)", cname);
            if (target->sym && (target->sym->has_const || target->sym->is_enum_item))
                sema_error(s, target->token, "cannot assign to '%s', which is an enum item",
                           target->sym->name);

            /* An operator overload `T::op=` on the target's type wins. */
            Symbol *ov = NULL;
            bool has_op = false;
            if (tt && tt->members) {
                Array *cands = arena_array_new(s->arena, sizeof(Symbol *));
                collect_scope_symbols(tt->members, opname, cands);
                if (array_length(cands) > 0) {
                    has_op = true;
                    Type *argt[2] = { tt, vt };
                    ov = pick_overload(s, cands, NULL, argt, 2, op, "operator", opname);
                    if (!ov) {
                        char got[64];
                        type_str(vt, got, sizeof(got));
                        sema_error(s, op, "no matching '%s' operator for '%s' and '%s'",
                                   opname, tt->name, got);
                    }
                }
            }

            /* Build the value: `T::op=(target, value)` or `target op value`
               (which may itself resolve to a binary operator overload). */
            ASTNode *opexpr = NULL;
            if (ov) {
                opexpr = make_op_call(s, tt, opname, ov, target, value, op);
            } else if (has_op) {
                /* The type defines the operator but nothing matched; reported. */
            } else {
                Token base = op;
                base.kind = compound_base_op(op.kind);
                base.length = 1;   /* the AST shows the base operator */
                opexpr = ast_node_new(s->arena, AST_BINARY_EXPR, base);
                opexpr->as.binary.left = target;
                opexpr->as.binary.op = base;
                opexpr->as.binary.right = value;
                resolve_binary(s, opexpr, tt, vt, op, opname);
            }

            if (reference_target) {
                node->kind = AST_ASSIGN;
                node->as.assign.target = reference_lvalue;
                node->as.assign.value = opexpr;
                node->as.assign.is_declaration = false;
                node->sym = reference_lvalue->sym;
                node->sema.reference_store = true;
                node->sema.reference_compound_source = target->as.unary.operand;
                node->type = reference_target;
                break;
            }
            /* Rewrite in place into the matching assignment form. */
            if (target->kind == AST_PATH && array_length(target->as.path.parts) > 1) {
                size_t n = array_length(target->as.path.parts);
                PathSegment *last = (PathSegment *)array_get(target->as.path.parts, n - 1);
                ASTNode *prefix = path_prefix(s, target, n - 1);
                Symbol *msym = target->sym;
                node->kind = AST_MEMBER_ASSIGN;
                node->as.member_assign.target = prefix;
                node->as.member_assign.member = last->name;
                node->as.member_assign.value = opexpr;
                node->as.member_assign.is_static = last->is_static;
                node->sym = msym;
            } else if (target->kind == AST_MEMBER_ACCESS) {
                node->kind = AST_MEMBER_ASSIGN;
                node->as.member_assign.target = target->as.member_access.object;
                node->as.member_assign.member = target->as.member_access.member;
                node->as.member_assign.value = opexpr;
                node->as.member_assign.is_static = target->as.member_access.is_static;
                node->sym = target->sym;
            } else {
                node->kind = AST_ASSIGN;
                node->as.assign.target = target;
                node->as.assign.value = opexpr;
                node->as.assign.is_declaration = false;
                node->sym = (target->kind == AST_PATH) ? target->sym : NULL;
            }
            node->type = tt;
            break;
        }

        case AST_MEMBER_ASSIGN: {
            check_member_assign(s, node, scope);
            break;
        }

        case AST_RETURN: {
            ASTNode *value = node->as.ret.value;
            if (value && value->kind == AST_FUNC_LITERAL)
                value->sema.infer_return_captures = true;
            const char *name = simple_path_name(value);
            if (type_is_tagged(s->current_ret) && name && !value->as.path.is_global) {
                Symbol *source = scope_lookup(scope, name);
                if (source && source->is_owned && source->def_func == s->cur_func) {
                    /* This path exits the function. Transfer only when the
                       final analysis proves this local actually has an owner. */
                    value->sema.owned_read = true;
                    node->sema.return_transfer = true;
                    source->ownership_root->ownership_returned = true;
                }
            }
            Type *vt = value ? check_expr_as(s, value, scope, s->current_ret) : s->types.void_type;
            if (type_is_tagged(s->current_ret)) record_borrow_escape(s, value, scope, false);
            if (s->current_ret && !assignable(s, s->current_ret, vt)) {
                char want[64], got[64];
                type_str(s->current_ret, want, sizeof(want));
                type_str(vt, got, sizeof(got));
                sema_error(s, node->token, "cannot return '%s' from a function returning '%s'", got, want);
            }
            node->type = vt;
            /* A return ends every path through the function, so the moved
               states of its bindings are dead past this point: a move on one
               branch that returns cannot poison a move on another. */
            for (Scope *at = scope; at; at = at->parent) {
                for (size_t i = 0; i < array_length(at->symbols); i++) {
                    Symbol *sym = *(Symbol **)array_get(at->symbols, i);
                    if (sym && sym->def_func == s->cur_func) sym->is_moved = false;
                }
            }
            break;
        }

        case AST_IF: {
            Type *ct = check_expr(s, node->as.if_stmt.cond, scope);
            if (is_void_type(ct))
                sema_error(s, node->as.if_stmt.cond->token,
                           "cannot use a value of type 'void' as a condition");
            else if (is_packed_agg(ct))
                sema_error(s, node->as.if_stmt.cond->token,
                           "cannot test struct value '%s'", ct->name);
            check_stmt(s, node->as.if_stmt.then_branch, scope);
            check_stmt(s, node->as.if_stmt.else_branch, scope);
            break;
        }

        case AST_WHILE: {
            Type *ct = check_expr(s, node->as.while_stmt.cond, scope);
            if (is_void_type(ct))
                sema_error(s, node->as.while_stmt.cond->token,
                           "cannot use a value of type 'void' as a condition");
            else if (is_packed_agg(ct))
                sema_error(s, node->as.while_stmt.cond->token,
                           "cannot test struct value '%s'", ct->name);
            s->loop_depth++;
            check_stmt(s, node->as.while_stmt.body, scope);
            s->loop_depth--;
            break;
        }

        case AST_FOR: {
            /* The header introduces a scope, so the counter declared with
               `local` lives only for the loop (and `local` is allowed here even
               at file scope, where it is otherwise rejected). */
            Scope *loop = scope_new(s->arena, scope);
            check_stmt(s, node->as.for_stmt.init, loop);
            /* A missing condition is always true (`for (;;)`, Decision 5). */
            if (node->as.for_stmt.cond) {
                Type *ct = check_expr(s, node->as.for_stmt.cond, loop);
                if (is_void_type(ct))
                    sema_error(s, node->as.for_stmt.cond->token,
                               "cannot use a value of type 'void' as a condition");
                else if (is_packed_agg(ct))
                    sema_error(s, node->as.for_stmt.cond->token,
                               "cannot test struct value '%s'", ct->name);
            }
            s->loop_depth++;
            check_stmt(s, node->as.for_stmt.step, loop);
            check_stmt(s, node->as.for_stmt.body, loop);
            s->loop_depth--;
            break;
        }

        case AST_SWITCH: {
            Type *st = node->as.switch_stmt.expr
                           ? check_expr(s, node->as.switch_stmt.expr, scope)
                           : s->types.unknown;
            if (is_void_type(st))
                sema_error(s, node->as.switch_stmt.expr->token,
                           "cannot use a value of type 'void' as a switch value");
            Array *cases = node->as.switch_stmt.cases;
            for (size_t i = 0; i < array_length(cases); i++) {
                ASTNode *c = *(ASTNode **)array_get(cases, i);
                ASTNode *v = c->as.case_stmt.value;
                check_case_type(s, st, v, check_expr(s, v, scope));
                ASTNode *hi = c->as.case_stmt.range_hi;
                /* A type with `::==` matches through it, so `switch` agrees
                   with `if`. Codegen reads the member off the case. */
                if (!hi) c->sym = comparison_member(st, TOKEN_EQUAL_EQUAL);
                if (hi) {
                    check_case_type(s, st, hi, check_expr(s, hi, scope));
                    if (st && !range_switch_kind(st)) {
                        sema_error(s, v->token,
                                   "a range case needs an integer or enum switch value, not '%s'",
                                   st->name ? st->name : "?");
                    } else {
                        long long lo;
                        if (!int_const_value(v, &lo))
                            sema_error(s, v->token,
                                       "a range bound must be a constant integer");
                        else {
                            long long hi_v;
                            if (!int_const_value(hi, &hi_v))
                                sema_error(s, hi->token,
                                           "a range bound must be a constant integer");
                        }
                    }
                }
                ASTNode *g = c->as.case_stmt.guard;
                if (g) {
                    Type *gt = check_expr(s, g, scope);
                    if (is_void_type(gt))
                        sema_error(s, g->token,
                                   "cannot use a value of type 'void' as a condition");
                    else if (is_packed_agg(gt))
                        sema_error(s, g->token, "cannot test struct value '%s'", gt->name);
                }
                check_stmt(s, c->as.case_stmt.body, scope);
            }
            check_stmt(s, node->as.switch_stmt.default_body, scope);
            /* An enum switch that misses items and has no `default` does
               nothing for them: warn. */
            if (st && st->kind == TYPE_ENUM && !node->as.switch_stmt.default_body) {
                Symbol *missing = NULL;
                if (!enum_cases_cover(st, cases, &missing) && missing)
                    sema_warning(s, node->token,
                                 "switch on '%s' has no case for '%s' and no default",
                                 st->name, missing->name);
            }
            break;
        }

        case AST_BREAK:
            if (s->loop_depth == 0)
                sema_error(s, node->token, "'break' outside a loop");
            break;

        case AST_CONTINUE:
            if (s->loop_depth == 0)
                sema_error(s, node->token, "'continue' outside a loop");
            break;

        case AST_BLOCK:
            check_block(s, node, scope);
            break;

        /* A function-type alias is fully handled in `collect_types`
           (`plans/done/function_type_aliases.md`); nothing to check here. */
        case AST_TYPE_ALIAS:
            if (node->as.type_alias.incomplete && scope != s->global)
                sema_error(s, node->token, "incomplete type declarations must be at the top level of a file or extern namespace");
            break;

        default:
            check_expr(s, node, scope);
            break;
    }
}

/* These two forms have identical observable lifetimes:
   return () { ... }, and f := () { ... } immediately followed by return f.
   Mark the latter before checking the closure body. */
static void mark_immediate_closure_return(ASTNode *bind, ASTNode *ret) {
    if (!bind || !ret || ret->kind != AST_RETURN) return;
    ASTNode *result = ret->as.ret.value;
    const char *name = simple_path_name(result);
    if (!name || result->as.path.is_global) return;
    ASTNode *closure = NULL;
    if (bind->kind == AST_BIND && strcmp(name, bind->as.bind.name) == 0) {
        closure = bind->as.bind.value;
    } else if (bind->kind == AST_ASSIGN && bind->as.assign.is_declaration) {
        ASTNode *target = bind->as.assign.target;
        const char *local = simple_path_name(target);
        if (local && !target->as.path.is_global && strcmp(name, local) == 0)
            closure = bind->as.assign.value;
    }
    if (closure && closure->kind == AST_FUNC_LITERAL)
        closure->sema.infer_return_captures = true;
}

static void check_block(Sema *s, ASTNode *block, Scope *scope) {
    if (!block) return;
    Scope *inner = scope_new(s->arena, scope);
    Scope *saved = s->ownership_scope;
    s->ownership_scope = inner;
    Array *stmts = block->as.block.stmts;
    for (size_t i = 0; i < array_length(stmts); i++) {
        ASTNode *stmt = *(ASTNode **)array_get(stmts, i);
        if (s->func_depth > 0 && i + 1 < array_length(stmts))
            mark_immediate_closure_return(stmt, *(ASTNode **)array_get(stmts, i + 1));
        check_stmt(s, stmt, inner);
    }
    s->ownership_scope = saved;
}

/* Semantic analysis ends after ordinary type and scope checking. */

void sema_init(Sema *s, Arena *arena, Diagnostics *diag) {
    /* Callers pass a stack struct, so start from a defined state: every field is
       read somewhere (`cur_receiver`/`cur_owner` are saved and restored around
       each method body), and a missed assignment must not turn into
       stack-dependent behaviour. */
    memset(s, 0, sizeof *s);
    s->arena = arena;
    type_context_init(&s->types, arena);

    s->global = scope_new(arena, NULL);










    s->current = s->global;
    s->current_ret = NULL;
    s->had_error = false;
    s->diag = diag;
    s->programs = arena_array_new(s->arena, sizeof(ProgramUnit *));
    s->loaded = arena_array_new(s->arena, sizeof(char *));
    s->main_dir = ".";
    s->global_size = 0;
    s->func_depth = 0;
    s->loop_depth = 0;
    s->in_default = 0;
    s->default_member = NULL;
    s->in_callee = 0;
    s->cur_func = 0;
    s->func_seq = 0;
    s->func_stack = arena_array_new(s->arena, sizeof(ASTNode *));
    s->field_enclosing = NULL;
    s->inst_depth = 0;
    s->inst_frames = arena_array_new(s->arena, sizeof(InstFrame));
    s->defer_inst = false;
    s->pending_insts = arena_array_new(s->arena, sizeof(Type *));
    /* The application supplies native declarations before checking. */
}

/* Assign byte offsets to the static members of `t`, recursing into nested
   type members. Statics that already have a slot are left alone, so a type
   reachable from several globals is only laid out once. Constant enum items
   are compile-time values and take no storage; a non-constant item
   (`A = uint(1)`) is a static and does. */
static bool layout_advance(Sema *s, Token token, size_t *cursor, Type *type, bool align, ptrdiff_t *slot) {
    size_t a = align ? type_align(type) : 1;
    size_t width = type_size(type);
    if (*cursor > PTRDIFF_MAX || a - 1 > (size_t)PTRDIFF_MAX - *cursor) {
        sema_error(s,token,"storage layout alignment overflow"); return false;
    }
    size_t offset = (*cursor + a - 1) & ~(a - 1);
    if (width > (size_t)PTRDIFF_MAX - offset) {
        sema_error(s,token,"storage layout size overflow"); return false;
    }
    *slot = (ptrdiff_t)offset; *cursor = offset + width; return true;
}

static void assign_type_statics(Sema *s, Type *t) {
    if (!t || t->is_template || !t->members) return;
    Array *ms = t->members->symbols;
    for (size_t j = 0; j < array_length(ms); j++) {
        Symbol *m = *(Symbol **)array_get(ms, j);
        if (!m) continue;
        if (m->kind == SYM_TYPE) {
            assign_type_statics(s, m->type);
        } else if (m->is_global && !m->has_const && m->slot == -1) {
            if (!layout_advance(s,m->decl_tok,&s->global_size,m->type,m->address_taken,&m->slot)) m->slot = 0;
        }
    }
}

/* Assign byte offsets to the instance members of every object type, and record
   each type's total field size. Runs after the check phase so every member's
   type is final.

   The layout is C's: each member at its natural alignment and the object
   padded to its own, so a `{}` object's fields are readable as a C struct
   (`docs/obj.md`). The field bytes start 8 bytes into the object, after the
   `Obj` header, which is aligned for every member type. */
static void layout_object_type(Sema *s, Type *t) {
        if (!t || t->referent || t->kind != TYPE_OBJ || t->laid_out || t->is_template) return;
        layout_object_type(s, t->super_type);
        size_t off = t->super_type ? t->super_type->size : 0;
        size_t align = t->super_type ? t->super_type->alignment : 1;
        Array *ms = t->members->symbols;
        for (size_t j = 0; j < array_length(ms); j++) {
            Symbol *m = *(Symbol **)array_get(ms, j);
            if (!m || m->is_global || m->kind == SYM_TYPE || m->is_generic) continue;
            if (m->inherited_from) {
                m->slot = m->inherited_from->slot;
                continue;
            }
            size_t a = type_align(m->type);
            if (a > align) align = a;
            if (!layout_advance(s,m->decl_tok,&off,m->type,true,&m->slot)) m->slot = 0;
        }
        if (align - 1 > (size_t)PTRDIFF_MAX - off) sema_error(s,t->decl_sym ? t->decl_sym->decl_tok : (Token){0},"object layout alignment overflow");
        else t->size = (off + align - 1) & ~(align - 1);
        t->laid_out = true;
        t->alignment = align;
}

static void assign_field_offsets(Sema *s) {
    for (size_t i = 0; i < array_length(s->types.all); i++) {
        Type *t = *(Type **)array_get(s->types.all, i);
        layout_object_type(s, t);
    }
}

/* Assign byte offsets to globals and static members. Runs after the check
   phase so every type is final and `type_size` is accurate. */
static void assign_global_slots(Sema *s) {
    s->global_size = 0;
    Array *syms = s->global->symbols;
    for (size_t i = 0; i < array_length(syms); i++) {
        Symbol *sym = *(Symbol **)array_get(syms, i);
        if (!sym) continue;
        if (sym->kind == SYM_TYPE) {
            assign_type_statics(s, sym->type);
        } else if (sym->is_global) {
            if (!layout_advance(s,sym->decl_tok,&s->global_size,sym->type,sym->address_taken,&sym->slot)) sym->slot = 0;
            /* A value whose type carries static members (`box = {}` with
               `box::helper`) owns their storage too. */
            assign_type_statics(s, sym->type);
        }
    }
    /* Statics of types that no global names (e.g. a type declared inside a
       function) still need storage. */
    for (size_t i = 0; i < array_length(s->types.all); i++) {
        Type *t = *(Type **)array_get(s->types.all, i);
        if (t) assign_type_statics(s, t);
    }
}

/* The embedded prelude key `path` names, or NULL when it is not one of the
   prelude's own files. Matched by path suffix, so the absolute spelling the
   language server arrives with (`/mnt/c/…/src/prelude/core.oby`) works. */
static const char *prelude_key_for(const char *path) {
    size_t pl = strlen(path);
    const EmbeddedFile *files = NULL;
    size_t count = embed_static_files(&files);
    for (size_t i = 0; i < count; i++) {
        const char *key = files[i].path;
        size_t kl = strlen(key);
        if (kl == 0 || pl < kl) continue;
        if (strcmp(path + pl - kl, key) != 0) continue;
        if (pl > kl && path[pl - kl - 1] != '/') continue;   /* a path tail, not a name tail */
        return key;
    }
    return NULL;
}

/* Register the entry file in the pragma-once set. A `use` that leads back to
   it is then a no-op, and when the entry *is* one of the embedded prelude files
   — the language server checks `src/prelude/File.oby` while it is open in the
   editor — its key is registered too, so the prelude's own import of that file
   does not load a second copy whose definitions would clash with the entry's. */
static void seed_entry_loaded(Sema *s, const char *entry) {
    size_t el = strlen(entry);
    char *stored = (char *)arena_alloc(s->arena, el + 1);
    memcpy(stored, entry, el + 1);
    array_push(s->loaded, &stored);

    const char *key = prelude_key_for(entry);
    if (key) {
        size_t kl = strlen(key);
        char *kstored = (char *)arena_alloc(s->arena, kl + 1);
        memcpy(kstored, key, kl + 1);
        array_push(s->loaded, &kstored);
    }
}

void sema_check(Sema *s, ASTNode *program, const char *path) {
    /* One canonical spelling for the entry, so a `use` that leads back to it
       is recognized as already loaded. */
    char *entry = path_normalize(s->arena, path);
    s->main_dir = path_dir(entry, s->arena);
    const char *main_file = s->diag->file;
    const char *main_src = s->diag->source;
    /* Nothing is checked while definitions are still being registered: an
       instantiated body may name a global declared in a later statement or
       unit. Instances queue and are checked once all units are collected. */
    s->defer_inst = true;

    scope_define(s->arena, s->global, "byte", s->types.byte, SYM_TYPE, false);
    scope_define(s->arena, s->global, "CVaList", s->types.c_va_list, SYM_TYPE, false);
    scope_define(s->arena, s->global, "bool", s->types.bool_type, SYM_TYPE, false);
    scope_define(s->arena, s->global, "object", s->types.object, SYM_TYPE, false);
    scope_define(s->arena, s->global, "void", s->types.void_type, SYM_TYPE, false);
    scope_define(s->arena, s->global, "String", s->types.string, SYM_TYPE, false);
    scope_define(s->arena, s->global, "float", s->types.float_type, SYM_TYPE, false);
    scope_define(s->arena, s->global, "double", s->types.double_type, SYM_TYPE, false);
    scope_define(s->arena, s->global, "int", s->types.int_type, SYM_TYPE, false);
    scope_define(s->arena, s->global, "uint", s->types.uint_type, SYM_TYPE, false);
    scope_define(s->arena, s->global, "int8", s->types.int8_type, SYM_TYPE, false);
    scope_define(s->arena, s->global, "uint16", s->types.uint16_type, SYM_TYPE, false);
    scope_define(s->arena, s->global, "int64", s->types.int64_type, SYM_TYPE, false);
    scope_define(s->arena, s->global, "uint64", s->types.uint64_type, SYM_TYPE, false);

    /* The entry is registered before the prelude loads: an import that leads
       back to it — or, when it is a prelude file being edited, to its embedded
       copy — becomes a pragma-once no-op rather than a second compile. */
    seed_entry_loaded(s, entry);

    /* The prelude is injected before the user script. */
    load_prelude(s);
    if (s->had_error) return;

    /* String's intrinsic fields: the C String struct's data buffer and length.
       Field indices 0 and 1 are what the VM's GETFIELD special-cases. */
    Symbol *buf = scope_define(s->arena, s->types.string->members, "buffer",
                               type_array(&s->types, s->types.byte, 0), SYM_MEMBER, false);
    assign_member_slot(s, s->types.string, buf, false);
    Symbol *len = scope_define(s->arena, s->types.string->members, "length",
                               lookup_builtin(s, "int"), SYM_MEMBER, false);
    assign_member_slot(s, s->types.string, len, false);

    /* The entry file's name/source are already set on the diagnostics. */
    ProgramUnit *main_unit = (ProgramUnit *)arena_alloc(s->arena, sizeof(ProgramUnit));
    main_unit->program = program;
    main_unit->file = main_file;
    main_unit->source = main_src;

    /* A prelude file being edited imports its siblings from the prelude's own
       directory — the embedded copy — when the path it arrived with has no
       directory on this side, which is what happens when a client elsewhere
       (Zed on Windows, say) labels the file with its own path spelling. */
    const char *import_dir = s->main_dir;
    const char *prelude_key = prelude_key_for(entry);
    main_unit->is_prelude = prelude_key != NULL;
    if (prelude_key && !source_exists(s, s->main_dir))
        import_dir = path_dir(prelude_key, s->arena);

    /* Imports are pushed ahead of the file that `use`s them, so a program is
       compiled after everything it depends on. */
    s->loading_prelude = main_unit->is_prelude;
    collect_types(s, program, import_dir);
    s->loading_prelude = false;
    main_unit->type_count = array_length(s->global->symbols);
    array_push(s->programs, &main_unit);
    if (s->had_error) return; /* a failed import is fatal */

    for (size_t i = 0; i < array_length(s->programs); i++) {
        ProgramUnit *u = *(ProgramUnit **)array_get(s->programs, i);
        diag_set_source(s->diag, u->file, u->source);
        collect_defs(s, u->program);
    }
    s->defer_inst = false;
    for (size_t i = 0; i < array_length(s->types.all); i++) {
        Type *type = *(Type **)array_get(s->types.all, i);
        if (type->definition || type->origin) synchronize_inherited_members(s, type, 0);
    }
    check_pending_instances(s);

    for (size_t i = 0; i < array_length(s->programs); i++) {
        ProgramUnit *u = *(ProgramUnit **)array_get(s->programs, i);
        diag_set_source(s->diag, u->file, u->source);
        Array *stmts = u->program->as.program.stmts;
        for (size_t j = 0; j < array_length(stmts); j++) {
            check_stmt(s, *(ASTNode **)array_get(stmts, j), s->global);
        }
    }

    complete_virtual_methods(s);
    if (s->had_error) return;
    assign_field_offsets(s);
    assign_global_slots(s);
    if (!s->had_error) static_ownership_check(s);
    if (!s->had_error) concurrency_analyze(s, NULL, 0);
    if (!s->had_error) concurrency_check_threads(s);
}

#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "compiler/ast.h"

/* Kind names, for `ast_clone`'s unhandled-kind assert and `ast_validate`.
   Positional: a new kind adds its name here and moves AST_KIND_COUNT. */
static const char *const ast_kind_names[] = {
    "AST_PROGRAM", "AST_PACKED_DEF", "AST_TYPE_DEF", "AST_TYPE_ALIAS",
    "AST_ENUM_DEF", "AST_ARRAY_TYPE", "AST_FUNC_TYPE", "AST_BIND",
    "AST_ASSIGN", "AST_COMPOUND_ASSIGN", "AST_MEMBER_ASSIGN",
    "AST_MEMBER_ACCESS", "AST_CALL", "AST_INDEX", "AST_TABLE_LITERAL",
    "AST_ARRAY_LITERAL", "AST_INTERPOLATED_STRING", "AST_BINARY_EXPR",
    "AST_UNARY_EXPR", "AST_CONDITIONAL_EXPR", "AST_NUMBER_LITERAL", "AST_BOOL_LITERAL", "AST_STRING_LITERAL",
    "AST_CHAR_LITERAL", "AST_PATH", "AST_RETURN", "AST_BREAK",
    "AST_CONTINUE", "AST_IF", "AST_WHILE", "AST_FOR", "AST_SWITCH",
    "AST_CASE", "AST_NULL", "AST_USE", "AST_FUNC_LITERAL", "AST_EXTERN_DEF", "AST_EXTERN_BLOCK",
    "AST_PARAM", "AST_BLOCK", "AST_PACK_EXPANSION",
};
_Static_assert(sizeof ast_kind_names / sizeof ast_kind_names[0] == AST_KIND_COUNT,
               "ast_kind_names must name every AST kind");

const char *ast_kind_name(NodeType kind) {
    int k = (int)kind;
    if (k < 0 || k >= AST_KIND_COUNT) return "?";
    return ast_kind_names[k];
}

ASTNode *ast_node_new(Arena *arena, NodeType kind, Token token) {
    ASTNode *node = (ASTNode *)arena_alloc(arena, sizeof(ASTNode));
    if (!node) return NULL;
    /* The arena does not zero, so clear the whole node: every field the
       producer does not set must start defined (notably `as`). */
    memset(node, 0, sizeof(ASTNode));
    node->kind = kind;
    node->token = token;
    return node;
}

bool ast_call_shares_receiver(const ASTNode *call) {
    if (!call || call->kind != AST_CALL || !array_length(call->as.call.args)) return false;
    ASTNode *callee = call->as.call.callee;
    Symbol *target = callee ? callee->sym : NULL;
    return target && target->kind == SYM_MEMBER && !target->is_static && !target->is_global &&
        callee->kind == AST_MEMBER_ACCESS && !callee->as.member_access.is_static &&
        *(ASTNode **)array_get(call->as.call.args, 0) == callee->as.member_access.object;
}

/* ------------------------------------------------------------------ */
/* Cloning: how a generic type body is instantiated (`plans/done/generics.md`) */
/* ------------------------------------------------------------------ */

/* A deep copy. Names and string literals are shared (both live in the arena
   for the whole compile), while every child node and list is copied. Sema's
   annotations are deliberately NOT carried over — `type`/`sym`, a path's
   `syms`, a literal's `upvalues` and `func_id` start clear — so the copy can
   be checked on its own. */

static Array *clone_node_array(Arena *arena, Array *src);
static Array *clone_names(Arena *arena, Array *src);

static Array *clone_path_parts(Arena *arena, Array *src) {
    Array *dst = arena_array_new(arena, sizeof(PathSegment));
    if (!src || !dst) return dst;
    for (size_t i = 0; i < array_length(src); i++) {
        PathSegment *seg = (PathSegment *)array_get(src, i);
        PathSegment copy;
        copy.name = seg->name;
        copy.is_static = seg->is_static;
        copy.type_args = seg->type_args ? clone_node_array(arena, seg->type_args) : NULL;
        copy.tok = seg->tok;
        array_push(dst, &copy);
    }
    return dst;
}

static Array *clone_enum_items(Arena *arena, Array *src) {
    Array *dst = arena_array_new(arena, sizeof(EnumItem));
    if (!src || !dst) return dst;
    for (size_t i = 0; i < array_length(src); i++) {
        EnumItem *item = (EnumItem *)array_get(src, i);
        EnumItem copy = *item;
        copy.value = item->value ? ast_clone(arena, item->value) : NULL;
        array_push(dst, &copy);
    }
    return dst;
}

static Array *clone_names(Arena *arena, Array *src) {
    (void)arena;   /* the names themselves are shared, not copied */
    Array *dst = arena_array_new(arena, sizeof(char *));
    if (!src || !dst) return dst;
    for (size_t i = 0; i < array_length(src); i++) {
        char *name = *(char **)array_get(src, i);
        array_push(dst, &name);
    }
    return dst;
}

static Array *clone_node_array(Arena *arena, Array *src) {
    Array *dst = arena_array_new(arena, sizeof(ASTNode *));
    if (!src || !dst) return dst;
    for (size_t i = 0; i < array_length(src); i++) {
        ASTNode *child = *(ASTNode **)array_get(src, i);
        ASTNode *copy = ast_clone(arena, child);
        array_push(dst, &copy);
    }
    return dst;
}

ASTNode *ast_clone(Arena *arena, ASTNode *node) {
    if (!node) return NULL;
    ASTNode *c = ast_node_new(arena, node->kind, node->token);
    if (!c) return NULL;
    c->is_private = node->is_private;
    c->is_override = node->is_override;
    c->has_type_pack = node->has_type_pack;

    switch (node->kind) {
        case AST_PROGRAM:
            c->as.program.stmts = clone_node_array(arena, node->as.program.stmts);
            break;

        case AST_BLOCK:
            c->as.block.stmts = clone_node_array(arena, node->as.block.stmts);
            break;

        case AST_PACKED_DEF:
            c->as.packed_def.target = ast_clone(arena, node->as.packed_def.target);
            c->as.packed_def.element = ast_clone(arena, node->as.packed_def.element);
            c->as.packed_def.count = node->as.packed_def.count;
            c->as.packed_def.fields = node->as.packed_def.fields
                ? clone_node_array(arena, node->as.packed_def.fields) : NULL;
            c->as.packed_def.body = ast_clone(arena, node->as.packed_def.body);
            break;

        case AST_TYPE_DEF:
            c->as.type_def.super_type = ast_clone(arena, node->as.type_def.super_type);
            c->as.type_def.target = ast_clone(arena, node->as.type_def.target);
            c->as.type_def.body = ast_clone(arena, node->as.type_def.body);
            c->as.type_def.type_params =
                node->as.type_def.type_params
                    ? clone_names(arena, node->as.type_def.type_params)
                    : NULL;
            break;

        case AST_ENUM_DEF:
            c->as.enum_def.target = ast_clone(arena, node->as.enum_def.target);
            c->as.enum_def.items = clone_enum_items(arena, node->as.enum_def.items);
            break;

        case AST_ARRAY_TYPE:
            c->as.array_type.element = ast_clone(arena, node->as.array_type.element);
            c->as.array_type.length = node->as.array_type.length;
            c->as.array_type.has_length = node->as.array_type.has_length;
            break;

        case AST_FUNC_TYPE:
            c->as.func_type.params = clone_node_array(arena, node->as.func_type.params);
            if (node->as.func_type.param_moves) {
                c->as.func_type.param_moves = arena_array_new(arena, sizeof(bool));
                if (array_length(node->as.func_type.param_moves)) array_append(c->as.func_type.param_moves, node->as.func_type.param_moves->buffer, array_length(node->as.func_type.param_moves));
            }
            c->as.func_type.ret = ast_clone(arena, node->as.func_type.ret);


            break;

        case AST_BIND:
            c->as.bind.type = ast_clone(arena, node->as.bind.type);
            c->as.bind.name = node->as.bind.name;
            c->as.bind.value = ast_clone(arena, node->as.bind.value);
            break;

        case AST_TYPE_ALIAS:
            c->as.type_alias.incomplete = node->as.type_alias.incomplete;
            c->as.type_alias.name = node->as.type_alias.name;
            c->as.type_alias.type = ast_clone(arena, node->as.type_alias.type);
            c->as.type_alias.type_params =
                node->as.type_alias.type_params
                    ? clone_names(arena, node->as.type_alias.type_params)
                    : NULL;
            break;

        case AST_ASSIGN:
            c->as.assign.target = ast_clone(arena, node->as.assign.target);
            c->as.assign.value = ast_clone(arena, node->as.assign.value);
            c->as.assign.is_declaration = node->as.assign.is_declaration;
            break;

        case AST_COMPOUND_ASSIGN:
            c->as.compound.target = ast_clone(arena, node->as.compound.target);
            c->as.compound.op = node->as.compound.op;
            c->as.compound.value = ast_clone(arena, node->as.compound.value);
            break;

        case AST_MEMBER_ASSIGN:
            c->as.member_assign.declared_type = ast_clone(arena, node->as.member_assign.declared_type);
            c->as.member_assign.target = ast_clone(arena, node->as.member_assign.target);
            c->as.member_assign.member = node->as.member_assign.member;
            c->as.member_assign.member_tok = node->as.member_assign.member_tok;
            c->as.member_assign.value = ast_clone(arena, node->as.member_assign.value);
            c->as.member_assign.is_static = node->as.member_assign.is_static;
            c->as.member_assign.is_declaration = node->as.member_assign.is_declaration;
            break;

        case AST_MEMBER_ACCESS:
            c->as.member_access.object = ast_clone(arena, node->as.member_access.object);
            c->as.member_access.member = node->as.member_access.member;
            c->as.member_access.member_tok = node->as.member_access.member_tok;
            c->as.member_access.is_static = node->as.member_access.is_static;
            break;

        case AST_CALL:
            c->as.call.callee = ast_clone(arena, node->as.call.callee);
            c->as.call.args = clone_node_array(arena, node->as.call.args);
            break;

        case AST_INDEX:
            c->as.index.target = ast_clone(arena, node->as.index.target);
            c->as.index.index = ast_clone(arena, node->as.index.index);
            break;

        case AST_TABLE_LITERAL:
            c->as.table.fields = clone_node_array(arena, node->as.table.fields);
            break;

        case AST_ARRAY_LITERAL:
            c->as.array.elements = clone_node_array(arena, node->as.array.elements);
            c->as.array.repeat = ast_clone(arena, node->as.array.repeat);
            c->as.array.count_expr = ast_clone(arena, node->as.array.count_expr);
            break;

        case AST_INTERPOLATED_STRING:
            c->as.interpolated.parts = clone_node_array(arena, node->as.interpolated.parts);
            break;

        case AST_BINARY_EXPR:
            c->as.binary.left = ast_clone(arena, node->as.binary.left);
            c->as.binary.op = node->as.binary.op;
            c->as.binary.right = ast_clone(arena, node->as.binary.right);
            break;

        case AST_PACK_EXPANSION:
        case AST_UNARY_EXPR:
            c->as.unary.op = node->as.unary.op;
            c->as.unary.operand = ast_clone(arena, node->as.unary.operand);
            break;

        case AST_CONDITIONAL_EXPR:
            c->as.conditional.cond = ast_clone(arena, node->as.conditional.cond);
            c->as.conditional.then_expr = ast_clone(arena, node->as.conditional.then_expr);
            c->as.conditional.else_expr = ast_clone(arena, node->as.conditional.else_expr);
            break;

        case AST_BOOL_LITERAL:
        case AST_NUMBER_LITERAL:
        case AST_STRING_LITERAL:
        case AST_CHAR_LITERAL:
            c->as.literal.value = node->as.literal.value;
            c->as.literal.len = node->as.literal.len;
            break;

        case AST_PATH:
            c->as.path.parts = clone_path_parts(arena, node->as.path.parts);
            c->as.path.is_global = node->as.path.is_global;
            break;

        case AST_RETURN:
            c->as.ret.value = ast_clone(arena, node->as.ret.value);
            break;

        case AST_IF:
            c->as.if_stmt.cond = ast_clone(arena, node->as.if_stmt.cond);
            c->as.if_stmt.then_branch = ast_clone(arena, node->as.if_stmt.then_branch);
            c->as.if_stmt.else_branch = ast_clone(arena, node->as.if_stmt.else_branch);
            break;

        case AST_WHILE:
            c->as.while_stmt.cond = ast_clone(arena, node->as.while_stmt.cond);
            c->as.while_stmt.body = ast_clone(arena, node->as.while_stmt.body);
            break;

        case AST_FOR:
            c->as.for_stmt.init = ast_clone(arena, node->as.for_stmt.init);
            c->as.for_stmt.cond = ast_clone(arena, node->as.for_stmt.cond);
            c->as.for_stmt.step = ast_clone(arena, node->as.for_stmt.step);
            c->as.for_stmt.body = ast_clone(arena, node->as.for_stmt.body);
            break;

        case AST_SWITCH:
            c->as.switch_stmt.expr = ast_clone(arena, node->as.switch_stmt.expr);
            c->as.switch_stmt.cases = clone_node_array(arena, node->as.switch_stmt.cases);
            c->as.switch_stmt.default_body =
                ast_clone(arena, node->as.switch_stmt.default_body);
            break;

        case AST_CASE:
            c->as.case_stmt.value = ast_clone(arena, node->as.case_stmt.value);
            c->as.case_stmt.range_hi = ast_clone(arena, node->as.case_stmt.range_hi);
            c->as.case_stmt.guard = ast_clone(arena, node->as.case_stmt.guard);
            c->as.case_stmt.body = ast_clone(arena, node->as.case_stmt.body);
            break;

        case AST_USE:
            c->as.use.path = node->as.use.path;
            break;

        case AST_FUNC_LITERAL:
            c->as.func.params = clone_node_array(arena, node->as.func.params);
            c->as.func.move_captures = clone_node_array(arena, node->as.func.move_captures);
            c->as.func.ret_type = ast_clone(arena, node->as.func.ret_type);


            c->as.func.body = ast_clone(arena, node->as.func.body);
            c->as.func.type_params =
                node->as.func.type_params
                    ? clone_names(arena, node->as.func.type_params)
                    : NULL;
            break;

        case AST_EXTERN_BLOCK:
            c->as.extern_block.name = node->as.extern_block.name;
            c->as.extern_block.library = node->as.extern_block.library;
            c->as.extern_block.declarations = clone_node_array(arena, node->as.extern_block.declarations);
            break;

        case AST_EXTERN_DEF:
            c->as.extern_def.library = node->as.extern_def.library;
            c->as.extern_def.c_variadic = node->as.extern_def.c_variadic;
            c->as.extern_def.name = node->as.extern_def.name;
            c->as.extern_def.params = clone_node_array(arena, node->as.extern_def.params);
            c->as.extern_def.ret_type = ast_clone(arena, node->as.extern_def.ret_type);
            break;

        case AST_PARAM:
            c->as.param.type = ast_clone(arena, node->as.param.type);
            c->as.param.name = node->as.param.name;
            c->as.param.moves = node->as.param.moves;
            c->as.param.default_value = ast_clone(arena, node->as.param.default_value);


            break;

        /* Leaf statements carry nothing but their token. */
        case AST_BREAK:
        case AST_CONTINUE:
        case AST_NULL:
            break;

        default:
            /* Every kind is handled above, by hand. A missing case would
               clone a node with an empty union — silently. The parser test
               clones one node of every kind, so a new kind fails there. */
            fprintf(stderr, "ast_clone: unhandled node kind %d (%s)\n",
                    (int)node->kind, ast_kind_name(node->kind));
            assert(0 && "ast_clone: unhandled node kind");
            break;
    }
    return c;
}

/* ------------------------------------------------------------------ */
/* Validation: the invariants a parsed tree must hold                  */
/* ------------------------------------------------------------------ */

/* A debug pass over a freshly parsed tree (see `ast_validate` in ast.h). It
   checks the grammar's structural promises — required children, list forms,
   and the SEMA fields still clear — so a parser change that drops a child or
   writes an annotation early fails the parse corpus instead of surfacing
   later as a wrong program. */

typedef struct {
    size_t violations;
    bool report;         /* print each violation to stderr */
} AstCheck;

static void validate_node(AstCheck *v, const ASTNode *node);

static void v_report(AstCheck *v, const ASTNode *node, const char *fmt, ...) {
    char msg[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    if (v->report)
        fprintf(stderr, "ast_validate: line %d: %s: %s\n",
                node->token.line, ast_kind_name(node->kind), msg);
    v->violations++;
}

static void v_missing(AstCheck *v, const ASTNode *node, const char *field) {
    v_report(v, node, "missing %s", field);
}

/* A required child. */
static void v_req(AstCheck *v, const ASTNode *node, const ASTNode *child,
                  const char *field) {
    if (!child) { v_missing(v, node, field); return; }
    validate_node(v, child);
}

/* An optional child: validate it when present. */
static void v_opt(AstCheck *v, const ASTNode *child) {
    if (child) validate_node(v, child);
}

/* A list of nodes: required, elements non-NULL, each validated. */
static void v_list(AstCheck *v, const ASTNode *node, Array *list,
                   const char *field) {
    if (!list) { v_missing(v, node, field); return; }
    for (size_t i = 0; i < array_length(list); i++) {
        ASTNode *child = *(ASTNode **)array_get(list, i);
        if (!child) { v_report(v, node, "%s element %zu is NULL", field, i); continue; }
        validate_node(v, child);
    }
}

/* A list of names (type parameters): NULL or non-empty, names non-NULL. */
static void v_names(AstCheck *v, const ASTNode *node, Array *names,
                    const char *field) {
    if (!names) return;
    if (array_length(names) == 0) { v_report(v, node, "%s is empty", field); return; }
    for (size_t i = 0; i < array_length(names); i++) {
        if (!*(char **)array_get(names, i))
            v_report(v, node, "%s element %zu is NULL", field, i);
    }
}

/* A type reference: a path, an array type or a function type. */
static bool is_type_ref(const ASTNode *n) {
    return n && (n->kind == AST_PATH || n->kind == AST_ARRAY_TYPE ||
                 n->kind == AST_FUNC_TYPE || n->kind == AST_PACK_EXPANSION);
}

static void v_type(AstCheck *v, const ASTNode *node, const ASTNode *ref,
                   const char *field) {
    if (!ref) { v_missing(v, node, field); return; }
    if (!is_type_ref(ref)) v_report(v, node, "%s is not a type reference", field);
    validate_node(v, ref);
}

static void v_opt_type(AstCheck *v, const ASTNode *node, const ASTNode *ref,
                       const char *field) {
    if (ref) v_type(v, node, ref, field);
}

static bool is_compound_op(TokenKind kind) {
    switch (kind) {
        case TOKEN_PLUS_EQUAL:
        case TOKEN_MINUS_EQUAL:
        case TOKEN_STAR_EQUAL:
        case TOKEN_SLASH_EQUAL:
        case TOKEN_PERCENT_EQUAL:
        case TOKEN_AMP_EQUAL:
        case TOKEN_PIPE_EQUAL:
        case TOKEN_CARET_EQUAL:
        case TOKEN_SHIFT_LEFT_EQUAL:
        case TOKEN_SHIFT_RIGHT_EQUAL:
            return true;
        default:
            return false;
    }
}

/* A freshly parsed node carries no annotation: the node was zeroed and the
   parser wrote syntax only, so every SemaInfo field is clear. */
static bool sema_is_clear(const SemaInfo *sema) {
    static const SemaInfo zero;
    return memcmp(sema, &zero, sizeof zero) == 0;
}

static void validate_node(AstCheck *v, const ASTNode *node) {
    if (!node) return;

    /* A freshly parsed tree carries no annotation yet. */
    if (node->type) v_report(v, node, "SEMA: resolved type set before checking");
    if (node->sym)  v_report(v, node, "SEMA: resolved symbol set before checking");
    if (!sema_is_clear(&node->sema))
        v_report(v, node, "SEMA: annotations set before checking");

    switch (node->kind) {
        case AST_PROGRAM:
            v_list(v, node, node->as.program.stmts, "statement list");
            break;

        case AST_BLOCK:
            v_list(v, node, node->as.block.stmts, "statement list");
            break;

        case AST_PACKED_DEF:
            v_req(v, node, node->as.packed_def.target, "type name");
            if (node->as.packed_def.fields)
                v_list(v, node, node->as.packed_def.fields, "packed fields");
            else
                v_type(v, node, node->as.packed_def.element, "element type");
            if (node->as.packed_def.body &&
                node->as.packed_def.body->kind != AST_TABLE_LITERAL)
                v_report(v, node, "alias body is not a table literal");
            v_opt(v, node->as.packed_def.body);
            break;

        case AST_TYPE_DEF:
            v_req(v, node, node->as.type_def.target, "type name");
            v_opt(v, node->as.type_def.super_type);
            if (node->as.type_def.body &&
                node->as.type_def.body->kind != AST_TABLE_LITERAL)
                v_report(v, node, "member table is not a table literal");
            v_req(v, node, node->as.type_def.body, "member table");
            v_names(v, node, node->as.type_def.type_params, "type parameter list");
            break;

        case AST_TYPE_ALIAS:
            if (!node->as.type_alias.name) v_missing(v, node, "alias name");
            if (!node->as.type_alias.incomplete) v_type(v, node, node->as.type_alias.type, "aliased type");
            v_names(v, node, node->as.type_alias.type_params, "type parameter list");
            break;

        case AST_ENUM_DEF:
            v_req(v, node, node->as.enum_def.target, "enum name");
            if (!node->as.enum_def.items) { v_missing(v, node, "constant list"); break; }
            for (size_t i = 0; i < array_length(node->as.enum_def.items); i++) {
                EnumItem *item = (EnumItem *)array_get(node->as.enum_def.items, i);
                if (!item->name) v_report(v, node, "constant %zu has no name", i);
                if (item->auto_value != 0)
                    v_report(v, node, "SEMA: constant %zu carries a resolved value", i);
                v_opt(v, item->value);
            }
            break;

        case AST_ARRAY_TYPE:
            v_type(v, node, node->as.array_type.element, "element type");
            break;

        case AST_FUNC_TYPE:
            v_list(v, node, node->as.func_type.params, "parameter type list");
            if (node->as.func_type.param_moves && array_length(node->as.func_type.param_moves) != array_length(node->as.func_type.params))
                v_report(v, node, "parameter move modes must match parameter types");
            v_type(v, node, node->as.func_type.ret, "return type");
            break;

        case AST_BIND:
            v_opt_type(v, node, node->as.bind.type, "declared type");
            if (!node->as.bind.name) v_missing(v, node, "name");
            v_req(v, node, node->as.bind.value, "value");
            break;

        case AST_ASSIGN:
            v_req(v, node, node->as.assign.target, "target");
            v_req(v, node, node->as.assign.value, "value");
            break;

        case AST_COMPOUND_ASSIGN:
            v_req(v, node, node->as.compound.target, "target");
            v_req(v, node, node->as.compound.value, "value");
            if (!is_compound_op(node->as.compound.op.kind))
                v_report(v, node, "operator is not a compound assignment");
            break;

        case AST_MEMBER_ASSIGN:
            if (!node->as.member_assign.member) v_missing(v, node, "member name");
            if (!node->as.member_assign.target && !node->as.member_assign.is_static)
                v_report(v, node, "a targetless member assignment must be static");
            v_opt(v, node->as.member_assign.declared_type);
            v_opt(v, node->as.member_assign.target);
            v_req(v, node, node->as.member_assign.value, "value");
            break;

        case AST_MEMBER_ACCESS:
            v_req(v, node, node->as.member_access.object, "object");
            if (!node->as.member_access.member) v_missing(v, node, "member name");
            break;

        case AST_CALL:
            v_req(v, node, node->as.call.callee, "callee");
            v_list(v, node, node->as.call.args, "argument list");
            break;

        case AST_INDEX:
            v_req(v, node, node->as.index.target, "target");
            v_req(v, node, node->as.index.index, "index");
            break;

        case AST_TABLE_LITERAL:
            if (!node->as.table.fields) { v_missing(v, node, "member list"); break; }
            for (size_t i = 0; i < array_length(node->as.table.fields); i++) {
                ASTNode *field = *(ASTNode **)array_get(node->as.table.fields, i);
                if (!field) { v_report(v, node, "member %zu is NULL", i); continue; }
                if (field->kind != AST_ASSIGN && field->kind != AST_BIND &&
                    field->kind != AST_MEMBER_ASSIGN && field->kind != AST_ENUM_DEF)
                    v_report(v, node, "member %zu is not a member form", i);
                validate_node(v, field);
            }
            break;

        case AST_ARRAY_LITERAL:
            v_list(v, node, node->as.array.elements, "element list");
            if ((node->as.array.repeat == NULL) != (node->as.array.count_expr == NULL))
                v_report(v, node, "repeat and count must be set together");
            if (node->as.array.repeat) {
                if (array_length(node->as.array.elements) != 0)
                    v_report(v, node, "a repeat literal also lists elements");
                v_opt(v, node->as.array.repeat);
                v_opt(v, node->as.array.count_expr);
            }
            break;

        case AST_INTERPOLATED_STRING:
            v_list(v, node, node->as.interpolated.parts, "part list");
            break;

        case AST_BINARY_EXPR:
            v_req(v, node, node->as.binary.left, "left operand");
            v_req(v, node, node->as.binary.right, "right operand");
            break;

        case AST_PACK_EXPANSION:
        case AST_UNARY_EXPR:
            v_req(v, node, node->as.unary.operand, "operand");
            break;

        case AST_CONDITIONAL_EXPR:
            v_req(v, node, node->as.conditional.cond, "condition");
            v_req(v, node, node->as.conditional.then_expr, "then expression");
            v_req(v, node, node->as.conditional.else_expr, "else expression");
            break;

        case AST_BOOL_LITERAL:
            if (!node->as.literal.value ||
                (strcmp(node->as.literal.value, "true") && strcmp(node->as.literal.value, "false")))
                v_report(v, node, "not a boolean literal");
            break;
        case AST_NUMBER_LITERAL:
            if (!node->as.literal.value) v_missing(v, node, "literal text");
            if (node->token.kind != TOKEN_NUMBER && node->token.kind != TOKEN_FLOAT)
                v_report(v, node, "not a number token (%s)",
                         token_kind_name(node->token.kind));
            if (node->as.literal.value &&
                node->as.literal.len != strlen(node->as.literal.value))
                v_report(v, node, "literal length does not match its text");
            break;

        case AST_STRING_LITERAL:
            if (!node->as.literal.value) v_missing(v, node, "literal text");
            if (node->token.kind != TOKEN_STRING)
                v_report(v, node, "not a string token (%s)",
                         token_kind_name(node->token.kind));
            /* A string holds bytes, so `len` may exceed strlen (an embedded
               `\0`). */
            break;

        case AST_CHAR_LITERAL:
            if (!node->as.literal.value) v_missing(v, node, "literal text");
            if (node->token.kind != TOKEN_CHAR)
                v_report(v, node, "not a char token (%s)",
                         token_kind_name(node->token.kind));
            if (node->as.literal.value &&
                node->as.literal.len != strlen(node->as.literal.value))
                v_report(v, node, "literal length does not match its text");
            break;

        case AST_PATH:
            if (!node->as.path.parts) { v_missing(v, node, "path parts"); break; }
            if (array_length(node->as.path.parts) == 0)
                v_report(v, node, "an empty path");
            for (size_t i = 0; i < array_length(node->as.path.parts); i++) {
                PathSegment *seg = (PathSegment *)array_get(node->as.path.parts, i);
                if (!seg->name) v_report(v, node, "path part %zu has no name", i);
                if (seg->type_args) {
                    v_list(v, node, seg->type_args, "type argument list");
                }
            }
            break;

        case AST_RETURN:
            v_opt(v, node->as.ret.value);
            break;

        case AST_BREAK:
        case AST_CONTINUE:
        case AST_NULL:
            break;   /* leaves */

        case AST_IF:
            v_req(v, node, node->as.if_stmt.cond, "condition");
            v_req(v, node, node->as.if_stmt.then_branch, "then branch");
            if (node->as.if_stmt.else_branch &&
                node->as.if_stmt.else_branch->kind != AST_BLOCK &&
                node->as.if_stmt.else_branch->kind != AST_IF)
                v_report(v, node, "else branch is neither a block nor a nested if");
            v_opt(v, node->as.if_stmt.else_branch);
            break;

        case AST_WHILE:
            v_req(v, node, node->as.while_stmt.cond, "condition");
            v_req(v, node, node->as.while_stmt.body, "body");
            break;

        case AST_FOR:
            v_opt(v, node->as.for_stmt.init);
            v_opt(v, node->as.for_stmt.cond);
            v_opt(v, node->as.for_stmt.step);
            v_req(v, node, node->as.for_stmt.body, "body");
            break;

        case AST_SWITCH:
            v_req(v, node, node->as.switch_stmt.expr, "matched value");
            if (!node->as.switch_stmt.cases) { v_missing(v, node, "case list"); break; }
            for (size_t i = 0; i < array_length(node->as.switch_stmt.cases); i++) {
                ASTNode *c = *(ASTNode **)array_get(node->as.switch_stmt.cases, i);
                if (!c) { v_report(v, node, "case %zu is NULL", i); continue; }
                if (c->kind != AST_CASE)
                    v_report(v, node, "case %zu is not an AST_CASE", i);
                validate_node(v, c);
            }
            if (node->as.switch_stmt.default_body &&
                node->as.switch_stmt.default_body->kind != AST_BLOCK)
                v_report(v, node, "default body is not a block");
            v_opt(v, node->as.switch_stmt.default_body);
            break;

        case AST_CASE:
            v_req(v, node, node->as.case_stmt.value, "case value");
            v_req(v, node, node->as.case_stmt.body, "body");
            v_opt(v, node->as.case_stmt.range_hi);
            v_opt(v, node->as.case_stmt.guard);
            break;

        case AST_USE:
            if (!node->as.use.path) v_missing(v, node, "import path");
            break;

        case AST_FUNC_LITERAL:
            v_list(v, node, node->as.func.params, "parameter list");
            if (node->as.func.move_captures)
                v_list(v, node, node->as.func.move_captures, "move capture list");
            v_opt_type(v, node, node->as.func.ret_type, "return type");
            v_req(v, node, node->as.func.body, "body");
            v_names(v, node, node->as.func.type_params, "type parameter list");
            break;

        case AST_EXTERN_BLOCK:
            if (!node->as.extern_block.library) v_missing(v, node, "library path");
            v_list(v, node, node->as.extern_block.declarations, "C declarations");
            break;

        case AST_EXTERN_DEF:
            if (!node->as.extern_def.name) v_missing(v, node, "name");
            v_list(v, node, node->as.extern_def.params, "parameter list");
            v_opt_type(v, node, node->as.extern_def.ret_type, "return type");
            break;

        case AST_PARAM:
            if (!node->as.param.name && !node->as.param.type)
                v_report(v, node, "neither a name nor a type");
            if (node->as.param.type && !is_type_ref(node->as.param.type))
                v_report(v, node, "parameter type is not a type reference");
            v_opt(v, node->as.param.type);
            v_opt(v, node->as.param.default_value);
            break;

        case AST_KIND_COUNT:
            v_report(v, node, "not a node kind");
            break;
    }
}

static size_t validate_impl(const ASTNode *node, bool report) {
    AstCheck v = { 0 };
    v.report = report;
    validate_node(&v, node);
    return v.violations;
}

size_t ast_validate(const ASTNode *node) {
    return validate_impl(node, true);
}

size_t ast_validate_quiet(const ASTNode *node) {
    return validate_impl(node, false);
}

/* ------------------------------------------------------------------ */
/* Walking the tree                                                   */
/* ------------------------------------------------------------------ */

static void visit_list(Array *list, void *ctx, void (*visit)(ASTNode *, void *)) {
    if (!list) return;
    for (size_t i = 0; i < array_length(list); i++) {
        visit(*(ASTNode **)array_get(list, i), ctx);
    }
}

void ast_for_each_child(ASTNode *node, void *ctx, void (*visit)(ASTNode *, void *)) {
    if (!node) return;
    switch (node->kind) {
        case AST_PROGRAM: visit_list(node->as.program.stmts, ctx, visit); return;
        case AST_BLOCK:   visit_list(node->as.block.stmts, ctx, visit); return;
        case AST_BIND:
            visit(node->as.bind.type, ctx);
            visit(node->as.bind.value, ctx);
            return;
        case AST_ASSIGN:
            visit(node->as.assign.target, ctx);
            visit(node->as.assign.value, ctx);
            return;
        case AST_COMPOUND_ASSIGN:
            visit(node->as.compound.target, ctx);
            visit(node->as.compound.value, ctx);
            return;
        case AST_MEMBER_ASSIGN:
            visit(node->as.member_assign.declared_type, ctx);
            visit(node->as.member_assign.target, ctx);
            visit(node->as.member_assign.value, ctx);
            return;
        case AST_MEMBER_ACCESS:
            visit(node->as.member_access.object, ctx);
            return;
        case AST_CALL:
            visit(node->as.call.callee, ctx);
            visit_list(node->as.call.args, ctx, visit);
            return;
        case AST_INDEX:
            visit(node->as.index.target, ctx);
            visit(node->as.index.index, ctx);
            return;
        case AST_TABLE_LITERAL:
            visit_list(node->as.table.fields, ctx, visit);
            return;
        case AST_ARRAY_LITERAL:
            visit_list(node->as.array.elements, ctx, visit);
            visit(node->as.array.repeat, ctx);
            visit(node->as.array.count_expr, ctx);
            return;
        case AST_INTERPOLATED_STRING:
            visit_list(node->as.interpolated.parts, ctx, visit);
            return;
        case AST_BINARY_EXPR:
            visit(node->as.binary.left, ctx);
            visit(node->as.binary.right, ctx);
            return;
        case AST_PACK_EXPANSION:
        case AST_UNARY_EXPR:
            visit(node->as.unary.operand, ctx);
            return;
        case AST_CONDITIONAL_EXPR:
            visit(node->as.conditional.cond, ctx);
            visit(node->as.conditional.then_expr, ctx);
            visit(node->as.conditional.else_expr, ctx);
            return;
        case AST_RETURN:
            visit(node->as.ret.value, ctx);
            return;
        case AST_IF:
            visit(node->as.if_stmt.cond, ctx);
            visit(node->as.if_stmt.then_branch, ctx);
            visit(node->as.if_stmt.else_branch, ctx);
            return;
        case AST_WHILE:
            visit(node->as.while_stmt.cond, ctx);
            visit(node->as.while_stmt.body, ctx);
            return;
        case AST_FOR:
            visit(node->as.for_stmt.init, ctx);
            visit(node->as.for_stmt.cond, ctx);
            visit(node->as.for_stmt.step, ctx);
            visit(node->as.for_stmt.body, ctx);
            return;
        case AST_SWITCH:
            visit(node->as.switch_stmt.expr, ctx);
            visit_list(node->as.switch_stmt.cases, ctx, visit);
            visit(node->as.switch_stmt.default_body, ctx);
            return;
        case AST_CASE:
            visit(node->as.case_stmt.value, ctx);
            visit(node->as.case_stmt.range_hi, ctx);
            visit(node->as.case_stmt.guard, ctx);
            visit(node->as.case_stmt.body, ctx);
            return;
        case AST_FUNC_LITERAL:
            visit_list(node->as.func.params, ctx, visit);
            visit_list(node->as.func.move_captures, ctx, visit);
            visit(node->as.func.ret_type, ctx);
            visit(node->as.func.body, ctx);
            return;
        case AST_EXTERN_BLOCK:
            visit_list(node->as.extern_block.declarations, ctx, visit);
            return;
        case AST_EXTERN_DEF:
            visit_list(node->as.extern_def.params, ctx, visit);
            visit(node->as.extern_def.ret_type, ctx);
            return;
        case AST_PARAM:
            visit(node->as.param.type, ctx);
            visit(node->as.param.default_value, ctx);
            return;
        case AST_PACKED_DEF:
            visit(node->as.packed_def.target, ctx);
            visit(node->as.packed_def.element, ctx);
            visit_list(node->as.packed_def.fields, ctx, visit);
            visit(node->as.packed_def.body, ctx);
            return;
        case AST_TYPE_DEF:
            visit(node->as.type_def.target, ctx);
            visit(node->as.type_def.super_type, ctx);
            visit(node->as.type_def.body, ctx);
            return;
        case AST_TYPE_ALIAS:
            visit(node->as.type_alias.type, ctx);
            return;
        case AST_ENUM_DEF:
            visit(node->as.enum_def.target, ctx);
            if (node->as.enum_def.items) {
                for (size_t i = 0; i < array_length(node->as.enum_def.items); i++) {
                    EnumItem *item = (EnumItem *)array_get(node->as.enum_def.items, i);
                    visit(item->value, ctx);
                }
            }
            return;
        case AST_ARRAY_TYPE:
            visit(node->as.array_type.element, ctx);
            return;
        case AST_FUNC_TYPE:
            visit_list(node->as.func_type.params, ctx, visit);
            visit(node->as.func_type.ret, ctx);
            return;
        case AST_BOOL_LITERAL:
        case AST_NUMBER_LITERAL:
        case AST_STRING_LITERAL:
        case AST_CHAR_LITERAL:
        case AST_PATH:
        case AST_NULL:
        case AST_USE:
        case AST_BREAK:
        case AST_CONTINUE:
        case AST_KIND_COUNT:   /* not a kind; keeps the switch exhaustive */
            return;
    }
}

/* The value a `{}` literal writes for `m`, or NULL when it leaves `m` to its
   declared default. */
ASTNode *ast_table_field_value(ASTNode *table, const Symbol *m) {
    Array *fields = table->as.table.fields;
    for (size_t i = 0; i < array_length(fields); i++) {
        ASTNode *f = *(ASTNode **)array_get(fields, i);
        if (f && f->sym == m) {
            if (f->kind == AST_BIND) return f->as.bind.value;
            if (f->kind == AST_ASSIGN) return f->as.assign.value;
        }
    }
    return NULL;
}

/* Initializers can publish earlier fields even while the object is under
   construction. Only group fields when none of the initializers can reach
   the object through an implicit receiver. */
static void find_implicit_receiver(ASTNode *node, void *ctx) {
    bool *found = ctx;
    if (!node || *found) return;
    if (node->kind == AST_PATH && array_length(node->sema.syms)) {
        Symbol *first = *(Symbol **)array_get(node->sema.syms, 0);
        if (first->kind == SYM_MEMBER && !first->is_global && !first->is_static) {
            *found = true;
            return;
        }
    }
    ast_for_each_child(node, ctx, find_implicit_receiver);
}

bool ast_table_fields_independent(ASTNode *table) {
    Type *type = table->type;
    if (!type || array_length(type->initializers)) return false;
    Array *fields = table->as.table.fields;
    for (size_t i = 0; i < array_length(fields); i++) {
        ASTNode *field = *(ASTNode **)array_get(fields, i);
        if (field->kind == AST_MEMBER_ASSIGN) return false;
    }
    Array *members = type->members ? type->members->symbols : NULL;
    bool found = false;
    for (size_t i = 0; i < array_length(members); i++) {
        Symbol *m = *(Symbol **)array_get(members, i);
        if (!m || m->is_global || m->kind == SYM_TYPE) continue;
        ASTNode *value = ast_table_field_value(table, m);
        find_implicit_receiver(value ? value : m->init, &found);
    }
    return !found;
}

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "compiler/ast_emit.h"

/* ------------------------------------------------------------------ */
/* A growing text buffer, arena-backed                                 */
/* ------------------------------------------------------------------ */

typedef struct {
    Arena *arena;
    char *buf;
    size_t len, cap;
} Text;

static void t_reserve(Text *t, size_t extra) {
    if (t->len + extra + 1 <= t->cap) return;
    size_t cap = t->cap ? t->cap : 128;
    while (cap < t->len + extra + 1) cap *= 2;
    char *grown = (char *)arena_alloc(t->arena, cap);
    if (!grown) return;   /* out of memory: keep the prefix */
    if (t->buf) memcpy(grown, t->buf, t->len);
    t->buf = grown;
    t->cap = cap;
}

static void t_put_n(Text *t, const char *s, size_t n) {
    t_reserve(t, n);
    if (!t->buf) return;
    memcpy(t->buf + t->len, s, n);
    t->len += n;
    t->buf[t->len] = '\0';
}

static void t_put(Text *t, const char *s) { t_put_n(t, s, strlen(s)); }
static void t_char(Text *t, char c) { t_put_n(t, &c, 1); }
static void t_size(Text *t, size_t v) {
    char tmp[32];
    snprintf(tmp, sizeof tmp, "%zu", v);
    t_put(t, tmp);
}

static void t_indent(Text *t, int depth) {
    for (int i = 0; i < depth; i++) t_put(t, "    ");
}
static void t_token(Text *t, Token tok) {
    if (tok.start && tok.length) t_put_n(t, tok.start, tok.length);
}

/* ------------------------------------------------------------------ */
/* Emitting OBY source                                                 */
/* ------------------------------------------------------------------ */

static void emit_stmt(Text *t, const ASTNode *node, int depth);
static void emit_expr(Text *t, const ASTNode *node);
static void emit_type(Text *t, const ASTNode *node);

/* One byte, escaped for a string written with `quote`. The reader's escapes
   are `\` `"` `$` `n` `t` `r` `0` `e` `xNN` (`docs/grammar.md` §1); anything
   else non-printable goes out as `\xNN`. `$` is always escaped, so a `${`
   can never start on its own. */
static void t_escaped_byte(Text *t, unsigned char c, char quote) {
    switch (c) {
        case '\\': t_put(t, "\\\\"); return;
        case '\n': t_put(t, "\\n"); return;
        case '\t': t_put(t, "\\t"); return;
        case '\r': t_put(t, "\\r"); return;
        case '\0': t_put(t, "\\x00"); return;
        case '$':  t_put(t, "\\$"); return;
        default:
            if (c == (unsigned char)quote || c < 0x20 || c == 0x7f) {
                char tmp[8];
                snprintf(tmp, sizeof tmp, "\\x%02x", c);
                t_put(t, tmp);
            } else {
                t_char(t, (char)c);
            }
    }
}

static void t_quoted(Text *t, const char *bytes, size_t len, char quote) {
    t_char(t, quote);
    for (size_t i = 0; i < len; i++) t_escaped_byte(t, (unsigned char)bytes[i], quote);
    t_char(t, quote);
}

static void emit_type_args(Text *t, Array *args) {
    if (!args) return;
    t_char(t, '<');
    for (size_t i = 0; i < array_length(args); i++) {
        if (i) t_put(t, ", ");
        emit_type(t, *(ASTNode **)array_get(args, i));
    }
    t_char(t, '>');
}

static void emit_path(Text *t, const ASTNode *node) {
    if (node->as.path.is_global) t_char(t, '$');
    Array *parts = node->as.path.parts;
    for (size_t i = 0; i < array_length(parts); i++) {
        PathSegment *seg = (PathSegment *)array_get(parts, i);
        if (i) t_put(t, seg->is_static ? "::" : ".");
        t_put(t, seg->name ? seg->name : "");
        emit_type_args(t, seg->type_args);
    }
}

/* An element of `T[N]` or `struct T[N]`: a function type needs its own
   parentheses, or the suffix would attach to the result instead of the
   function (`((int) -> int)[]`). */
static void emit_suffixed_element(Text *t, const ASTNode *element) {
    if (element && element->kind == AST_FUNC_TYPE) {
        t_char(t, '(');
        emit_type(t, element);
        t_char(t, ')');
    } else {
        emit_type(t, element);
    }
}

static void emit_type(Text *t, const ASTNode *node) {
    if (!node) { t_put(t, "void"); return; }
    switch (node->kind) {
        case AST_PACK_EXPANSION:
            emit_type(t, node->as.unary.operand);
            t_put(t, "...");
            break;
        case AST_PATH:
            emit_path(t, node);
            break;
        case AST_ARRAY_TYPE:
            emit_suffixed_element(t, node->as.array_type.element);
            t_char(t, '[');
            if (node->as.array_type.has_length) t_size(t, node->as.array_type.length);
            t_char(t, ']');
            break;
        case AST_FUNC_TYPE: {
            t_char(t, '(');
            Array *params = node->as.func_type.params;
            for (size_t i = 0; i < array_length(params); i++) {
                if (i) t_put(t, ", ");
                if (node->as.func_type.param_moves && *(bool *)array_get(node->as.func_type.param_moves, i)) t_put(t, "move ");
                emit_type(t, *(ASTNode **)array_get(params, i));
            }
            t_put(t, ") -> ");
            emit_type(t, node->as.func_type.ret);
            break;
        }
        default:
            /* A type position holds a path, an array type or a function type
               on any clean parse; anything else is an error tree. */
            t_put(t, "void");
    }
}

static void emit_params(Text *t, Array *params) {
    for (size_t i = 0; i < array_length(params); i++) {
        ASTNode *p = *(ASTNode **)array_get(params, i);
        if (i) t_put(t, ", ");
        const char *name = p && p->kind == AST_PARAM ? p->as.param.name : NULL;
        const ASTNode *type = p && p->kind == AST_PARAM ? p->as.param.type : NULL;
        if (p && p->as.param.moves) t_put(t, "move ");
        if (p && false) t_put(t, "readonly ");
        if (type) emit_type(t, type);
        if (type && name) t_char(t, ' ');
        if (name) t_put(t, name);
        if (!type && !name) t_put(t, "void");
        if (p && p->as.param.default_value) {
            t_put(t, " = ");
            emit_expr(t, p->as.param.default_value);
        }
    }
}

static void emit_stmts(Text *t, Array *stmts, int depth) {
    for (size_t i = 0; i < array_length(stmts); i++) {
        ASTNode *s = *(ASTNode **)array_get(stmts, i);
        if (!s) continue;
        t_indent(t, depth);
        emit_stmt(t, s, depth);
        t_char(t, '\n');
    }
}

static void emit_block(Text *t, const ASTNode *block, int depth) {
    if (!block || block->kind != AST_BLOCK) { t_put(t, "{}"); return; }
    t_put(t, "{\n");
    emit_stmts(t, block->as.block.stmts, depth + 1);
    t_indent(t, depth);
    t_char(t, '}');
}

/* A `{ ... }` literal: member fields joined by `;`, which the table body
   treats as a terminator. */
static void emit_table(Text *t, const ASTNode *table, int depth) {
    Array *fields = table->as.table.fields;
    if (array_length(fields) == 0) { t_put(t, "{}"); return; }
    t_put(t, "{ ");
    for (size_t i = 0; i < array_length(fields); i++) {
        ASTNode *f = *(ASTNode **)array_get(fields, i);
        if (i) t_put(t, "; ");
        if (f) emit_stmt(t, f, depth);
    }
    t_put(t, " }");
}

static void emit_extern(Text *t, const ASTNode *node) {
    if (!node->as.extern_def.library) t_put(t, "extern ");
    t_put(t, node->as.extern_def.name ? node->as.extern_def.name : "?");
    t_char(t, '(');
    emit_params(t, node->as.extern_def.params);
    if (node->as.extern_def.c_variadic) t_put(t, array_length(node->as.extern_def.params) ? ", ..." : "...");
    t_char(t, ')');
    if (node->as.extern_def.ret_type) {
        t_put(t, " -> ");
        emit_type(t, node->as.extern_def.ret_type);
    }
}

/* A declared function may carry its own type parameters: `name = <T>(...)`.
   The parser keeps the names on the literal; the declaration writes them. */
static void emit_type_params_decl(Text *t, const ASTNode *value) {
    if (!value || value->kind != AST_FUNC_LITERAL || !value->as.func.type_params)
        return;
    t_char(t, '<');
    Array *names = value->as.func.type_params;
    for (size_t i = 0; i < array_length(names); i++) {
        if (i) t_put(t, ", ");
        t_put(t, *(char **)array_get(names, i));
        if (value->has_type_pack && i + 1 == array_length(names)) t_put(t, "...");
    }
    t_char(t, '>');
}

static void emit_func_literal(Text *t, const ASTNode *node, int depth) {
    t_char(t, '(');
    emit_params(t, node->as.func.params);
    t_char(t, ')');
    if (array_length(node->as.func.move_captures)) {
        t_put(t, " [");
        for (size_t i = 0; i < array_length(node->as.func.move_captures); i++) {
            if (i) t_put(t, ", ");
            t_put(t, "move ");
            emit_expr(t, *(ASTNode **)array_get(node->as.func.move_captures, i));
        }
        t_char(t, ']');
    }
    if (node->as.func.ret_type) {
        t_put(t, " -> ");
        emit_type(t, node->as.func.ret_type);
    }
    t_char(t, ' ');
    emit_block(t, node->as.func.body, depth);
}

/* True when an expression can be written without parentheses anywhere. A
   binary or a unary expression is the only shape whose binding could change
   when it is read back (a `(...)` group is not an AST node, so the extra
   parentheses never change the tree); everything else — literals, paths,
   calls, member reads, and table, array and function literals — is a primary
   the parser reads as one piece. */
static bool expr_plain(const ASTNode *n) {
    return n->kind != AST_BINARY_EXPR && n->kind != AST_UNARY_EXPR &&
           n->kind != AST_CONDITIONAL_EXPR;
}

static void emit_expr(Text *t, const ASTNode *node) {
    if (!node) { t_put(t, "null"); return; }
    bool plain = expr_plain(node);
    if (!plain) t_char(t, '(');

    switch (node->kind) {
        case AST_BOOL_LITERAL:
        case AST_NUMBER_LITERAL:
            t_put_n(t, node->as.literal.value ? node->as.literal.value : "0",
                    node->as.literal.value ? node->as.literal.len : 1);
            break;
        case AST_STRING_LITERAL:
            t_quoted(t, node->as.literal.value, node->as.literal.len, '"');
            break;
        case AST_CHAR_LITERAL: {
            long code = node->as.literal.value ? strtol(node->as.literal.value, NULL, 10) : 0;
            unsigned char byte = (unsigned char)code;
            t_quoted(t, (const char *)&byte, 1, '\'');
            break;
        }
        case AST_NULL:
            t_put(t, "null");
            break;
        case AST_PATH:
            emit_path(t, node);
            break;
        case AST_CALL: {
            if (node->token.kind == TOKEN_REGEX) {
                t_token(t, node->token);
                break;
            }
            if (node->token.kind == TOKEN_REGEX_MATCH) {
                t_char(t, '(');
                emit_expr(t, *(ASTNode **)array_get(node->as.call.args, 0));
                t_put(t, " =~ ");
                emit_expr(t, *(ASTNode **)array_get(node->as.call.args, 1));
                t_char(t, ')');
                break;
            }
            emit_expr(t, node->as.call.callee);
            t_char(t, '(');
            Array *args = node->as.call.args;
            for (size_t i = 0; i < array_length(args); i++) {
                if (i) t_put(t, ", ");
                emit_expr(t, *(ASTNode **)array_get(args, i));
            }
            t_char(t, ')');
            break;
        }
        case AST_INDEX:
            emit_expr(t, node->as.index.target);
            t_char(t, '[');
            emit_expr(t, node->as.index.index);
            t_char(t, ']');
            break;
        case AST_MEMBER_ACCESS:
            emit_expr(t, node->as.member_access.object);
            t_put(t, node->as.member_access.is_static ? "::" : ".");
            t_put(t, node->as.member_access.member ? node->as.member_access.member : "?");
            break;
        case AST_INTERPOLATED_STRING: {
            t_char(t, '"');
            Array *parts = node->as.interpolated.parts;
            for (size_t i = 0; i < array_length(parts); i++) {
                ASTNode *part = *(ASTNode **)array_get(parts, i);
                if (!part) continue;
                if (part->kind == AST_STRING_LITERAL) {
                    for (size_t j = 0; j < part->as.literal.len; j++)
                        t_escaped_byte(t, (unsigned char)part->as.literal.value[j], '"');
                } else {
                    t_put(t, "${");
                    emit_expr(t, part);
                    t_char(t, '}');
                }
            }
            t_char(t, '"');
            break;
        }
        case AST_BINARY_EXPR:
            emit_expr(t, node->as.binary.left);
            t_char(t, ' ');
            t_token(t, node->as.binary.op);
            t_char(t, ' ');
            emit_expr(t, node->as.binary.right);
            break;
        case AST_PACK_EXPANSION:
            emit_expr(t, node->as.unary.operand);
            t_put(t, "...");
            break;
        case AST_UNARY_EXPR:
            t_token(t, node->as.unary.op);
            // Parenthesize the operand so `(not name) { ... }` cannot be
            // mistaken for a function literal with a typed parameter.
            t_put(t, " (");
            emit_expr(t, node->as.unary.operand);
            t_char(t, ')');
            break;
        case AST_CONDITIONAL_EXPR:
            emit_expr(t, node->as.conditional.cond);
            t_put(t, " ? ");
            emit_expr(t, node->as.conditional.then_expr);
            t_put(t, " : ");
            emit_expr(t, node->as.conditional.else_expr);
            break;
        case AST_FUNC_LITERAL:
            emit_func_literal(t, node, 0);
            break;
        case AST_TABLE_LITERAL:
            emit_table(t, node, 0);
            break;
        case AST_ARRAY_LITERAL:
            t_char(t, '[');
            if (node->as.array.repeat) {
                emit_expr(t, node->as.array.repeat);
                t_put(t, "; ");
                emit_expr(t, node->as.array.count_expr);
            } else {
                Array *elements = node->as.array.elements;
                for (size_t i = 0; i < array_length(elements); i++) {
                    if (i) t_put(t, ", ");
                    emit_expr(t, *(ASTNode **)array_get(elements, i));
                }
            }
            t_char(t, ']');
            break;
        case AST_EXTERN_BLOCK:
            if (node->as.extern_block.name) {
                t_put(t, node->as.extern_block.name);
                t_put(t, " := ");
            }
            t_put(t, "extern \"C\" ");
            t_quoted(t, node->as.extern_block.library, strlen(node->as.extern_block.library), '"');
            t_put(t, " {\n");
            for (size_t i = 0; i < array_length(node->as.extern_block.declarations); i++) {
                t_indent(t, 1);
                emit_stmt(t, *(ASTNode **)array_get(node->as.extern_block.declarations, i), 1);
                t_char(t, '\n');
            }
            t_char(t, '}');
            break;
        case AST_EXTERN_DEF:
            emit_extern(t, node);
            break;
        default:
            /* A statement kind in expression position exists only in an
               error tree; write it out as a null so the shape stays a tree. */
            t_put(t, "null");
    }

    if (!plain) t_char(t, ')');
}

static void emit_stmt(Text *t, const ASTNode *node, int depth) {
    if (!node) return;
    if (node->is_private) t_put(t, "private ");
    if (node->is_override) t_put(t, "override ");
    switch (node->kind) {
        case AST_USE:
            t_put(t, "use \"");
            t_put(t, node->as.use.path ? node->as.use.path : "");
            t_char(t, '"');
            break;

        case AST_BIND:
            if (node->as.bind.type) {
                emit_type(t, node->as.bind.type);
                t_char(t, ' ');
            }
            t_put(t, node->as.bind.name ? node->as.bind.name : "?");
            t_put(t, node->as.bind.type ? " = " : " := ");
            emit_expr(t, node->as.bind.value);
            break;

        case AST_ASSIGN:
            emit_expr(t, node->as.assign.target);
            t_put(t, node->as.assign.is_declaration ? " := " : " = ");
            emit_type_params_decl(t, node->as.assign.value);
            emit_expr(t, node->as.assign.value);
            break;

        case AST_COMPOUND_ASSIGN:
            emit_expr(t, node->as.compound.target);
            t_char(t, ' ');
            t_token(t, node->as.compound.op);
            t_char(t, ' ');
            emit_expr(t, node->as.compound.value);
            break;

        case AST_MEMBER_ASSIGN:
            if (node->as.member_assign.declared_type) {
                emit_type(t, node->as.member_assign.declared_type);
                t_char(t, ' ');
            }
            if (node->as.member_assign.target) {
                emit_expr(t, node->as.member_assign.target);
                t_put(t, node->as.member_assign.is_static ? "::" : ".");
            } else if (node->as.member_assign.is_static) {
                t_put(t, "::");
            }
            t_put(t, node->as.member_assign.member ? node->as.member_assign.member : "?");
            t_put(t, node->as.member_assign.is_declaration && !node->as.member_assign.declared_type ? " := " : " = ");
            emit_type_params_decl(t, node->as.member_assign.value);
            emit_expr(t, node->as.member_assign.value);
            break;

        case AST_RETURN:
            t_put(t, "return");
            if (node->as.ret.value) {
                t_char(t, ' ');
                emit_expr(t, node->as.ret.value);
            }
            break;

        case AST_BREAK:
            t_put(t, "break");
            break;

        case AST_CONTINUE:
            t_put(t, "continue");
            break;

        case AST_IF:
            t_put(t, "if ");
            emit_expr(t, node->as.if_stmt.cond);
            t_char(t, ' ');
            emit_block(t, node->as.if_stmt.then_branch, depth);
            if (node->as.if_stmt.else_branch) {
                t_put(t, " else ");
                if (node->as.if_stmt.else_branch->kind == AST_IF)
                    emit_stmt(t, node->as.if_stmt.else_branch, depth);
                else
                    emit_block(t, node->as.if_stmt.else_branch, depth);
            }
            break;

        case AST_WHILE:
            t_put(t, "while ");
            emit_expr(t, node->as.while_stmt.cond);
            t_char(t, ' ');
            emit_block(t, node->as.while_stmt.body, depth);
            break;

        case AST_FOR:
            t_put(t, "for (");
            if (node->as.for_stmt.init) emit_stmt(t, node->as.for_stmt.init, depth);
            t_put(t, "; ");
            if (node->as.for_stmt.cond) emit_expr(t, node->as.for_stmt.cond);
            t_put(t, "; ");
            if (node->as.for_stmt.step) emit_stmt(t, node->as.for_stmt.step, depth);
            t_put(t, ") ");
            emit_block(t, node->as.for_stmt.body, depth);
            break;

        case AST_SWITCH: {
            t_put(t, "switch ");
            emit_expr(t, node->as.switch_stmt.expr);
            t_put(t, " {\n");
            Array *cases = node->as.switch_stmt.cases;
            for (size_t i = 0; i < array_length(cases); i++) {
                ASTNode *c = *(ASTNode **)array_get(cases, i);
                if (!c) continue;
                t_indent(t, depth + 1);
                emit_stmt(t, c, depth + 1);
                t_char(t, '\n');
            }
            if (node->as.switch_stmt.default_body) {
                t_indent(t, depth + 1);
                t_put(t, "default ");
                emit_block(t, node->as.switch_stmt.default_body, depth + 1);
                t_char(t, '\n');
            }
            t_indent(t, depth);
            t_char(t, '}');
            break;
        }

        case AST_CASE:
            t_put(t, "case ");
            emit_expr(t, node->as.case_stmt.value);
            if (node->as.case_stmt.range_hi) {
                t_put(t, "..");
                emit_expr(t, node->as.case_stmt.range_hi);
            }
            if (node->as.case_stmt.guard) {
                t_put(t, " if ");
                emit_expr(t, node->as.case_stmt.guard);
            }
            t_char(t, ' ');
            emit_block(t, node->as.case_stmt.body, depth);
            break;

        case AST_TYPE_DEF:
            emit_expr(t, node->as.type_def.target);
            t_put(t, " := type");
            if (node->as.type_def.type_params) {
                t_char(t, '<');
                Array *names = node->as.type_def.type_params;
                for (size_t i = 0; i < array_length(names); i++) {
                    if (i) t_put(t, ", ");
                    t_put(t, *(char **)array_get(names, i));
                    if (node->has_type_pack && i + 1 == array_length(names)) t_put(t, "...");
                }
                t_char(t, '>');
            }
            t_char(t, ' ');
            if (node->as.type_def.super_type) {
                t_put(t, "extends ");
                emit_type(t, node->as.type_def.super_type);
                t_char(t, ' ');
            }
            if (node->as.type_def.body) emit_table(t, node->as.type_def.body, depth);
            else t_put(t, "{}");
            break;

        case AST_ENUM_DEF: {
            emit_expr(t, node->as.enum_def.target);
            t_put(t, " := enum {\n");
            Array *items = node->as.enum_def.items;
            for (size_t i = 0; i < array_length(items); i++) {
                EnumItem *item = (EnumItem *)array_get(items, i);
                t_indent(t, depth + 1);
                t_put(t, item->name ? item->name : "?");
                if (item->value) {
                    t_put(t, " = ");
                    emit_expr(t, item->value);
                }
                t_put(t, ",\n");
            }
            t_indent(t, depth);
            t_char(t, '}');
            break;
        }

        case AST_PACKED_DEF:
            emit_expr(t, node->as.packed_def.target);
            t_put(t, " := struct ");
            if (node->as.packed_def.fields) {
                t_put(t, "{\n");
                for (size_t i = 0; i < array_length(node->as.packed_def.fields); i++) {
                    ASTNode *f = *(ASTNode **)array_get(node->as.packed_def.fields, i);
                    t_indent(t, depth + 1);
                    if (f->is_private) t_put(t, "private ");
                    emit_type(t, f->as.param.type);
                    t_char(t, ' ');
                    t_put(t, f->as.param.name);
                    t_char(t, '\n');
                }
                if (node->as.packed_def.body) {
                    Array *statics = node->as.packed_def.body->as.table.fields;
                    for (size_t i = 0; i < array_length(statics); i++) {
                        t_indent(t, depth + 1);
                        emit_stmt(t, *(ASTNode **)array_get(statics, i), depth + 1);
                        t_char(t, '\n');
                    }
                }
                t_indent(t, depth);
                t_char(t, '}');
                break;
            }
            emit_suffixed_element(t, node->as.packed_def.element);
            t_char(t, '[');
            t_size(t, node->as.packed_def.count);
            t_char(t, ']');
            if (node->as.packed_def.body) {
                t_char(t, ' ');
                emit_table(t, node->as.packed_def.body, depth);
            }
            break;

        case AST_TYPE_ALIAS:
            /* The keyword form: it writes any type, where the keyword-free form
               only writes a function type. */
            t_put(t, "type ");
            t_put(t, node->as.type_alias.name ? node->as.type_alias.name : "?");
            if (node->as.type_alias.type_params) {
                t_char(t, '<');
                Array *names = node->as.type_alias.type_params;
                for (size_t i = 0; i < array_length(names); i++) {
                    if (i) t_put(t, ", ");
                    t_put(t, *(char **)array_get(names, i));
                    if (node->has_type_pack && i + 1 == array_length(names)) t_put(t, "...");
                }
                t_char(t, '>');
            }
            if (!node->as.type_alias.incomplete) {
                t_put(t, " = ");
                emit_type(t, node->as.type_alias.type);
            }
            break;

        default:
            /* Every other kind is an expression (or a declaration whose
               `extern` form is one too); `emit_expr` writes it. */
            emit_expr(t, node);
    }
}

char *ast_emit(Arena *arena, const ASTNode *program) {
    Text t = { arena, NULL, 0, 0 };
    if (program && program->kind == AST_PROGRAM)
        emit_stmts(&t, program->as.program.stmts, 0);
    if (!t.buf) t_put(&t, "");
    return t.buf;
}

/* ------------------------------------------------------------------ */
/* Dumping a tree for comparison                                       */
/* ------------------------------------------------------------------ */

static void dump_node(Text *t, const ASTNode *node);

/* `name`, with the characters that would break a one-line dump escaped. */
static void dump_text(Text *t, const char *s, size_t n) {
    t_char(t, '"');
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c == '"' || c == '\\') { t_char(t, '\\'); t_char(t, (char)c); }
        else if (c == '\n') t_put(t, "\\n");
        else if (c == '\t') t_put(t, "\\t");
        else if (c == '\r') t_put(t, "\\r");
        else if (c < 0x20 || c == 0x7f) {
            char tmp[8];
            snprintf(tmp, sizeof tmp, "\\x%02x", c);
            t_put(t, tmp);
        } else t_char(t, (char)c);
    }
    t_char(t, '"');
}

static void dump_str(Text *t, const char *s) {
    if (!s) { t_char(t, '-'); return; }
    dump_text(t, s, strlen(s));
}

static void dump_list(Text *t, Array *nodes) {
    t_char(t, '(');
    for (size_t i = 0; i < array_length(nodes); i++) {
        if (i) t_char(t, ' ');
        dump_node(t, *(ASTNode **)array_get(nodes, i));
    }
    t_char(t, ')');
}

static void dump_names(Text *t, Array *names) {
    if (!names) { t_char(t, '-'); return; }
    t_char(t, '(');
    for (size_t i = 0; i < array_length(names); i++) {
        if (i) t_char(t, ' ');
        dump_str(t, *(char **)array_get(names, i));
    }
    t_char(t, ')');
}

static void dump_node(Text *t, const ASTNode *node) {
    if (!node) { t_char(t, '-'); return; }
    if (node->is_private) t_put(t, "private ");
    if (node->is_override) t_put(t, "override ");
    switch (node->kind) {
        case AST_PROGRAM:
            t_put(t, "(program ");
            dump_list(t, node->as.program.stmts);
            t_char(t, ')');
            break;

        case AST_BLOCK:
            t_put(t, "(block ");
            dump_list(t, node->as.block.stmts);
            t_char(t, ')');
            break;

        case AST_PACKED_DEF:
            t_put(t, "(struct-def ");
            dump_node(t, node->as.packed_def.target);
            t_char(t, ' ');
            if (node->as.packed_def.fields) {
                t_put(t, "fields=");
                dump_list(t, node->as.packed_def.fields);
                if (node->as.packed_def.body) {
                    t_put(t, " body=");
                    dump_node(t, node->as.packed_def.body);
                }
                t_char(t, ')');
                break;
            }
            dump_node(t, node->as.packed_def.element);
            t_put(t, " count=");
            t_size(t, node->as.packed_def.count);
            t_put(t, " body=");
            dump_node(t, node->as.packed_def.body);
            t_char(t, ')');
            break;

        case AST_TYPE_DEF:
            t_put(t, "(type-def ");
            dump_node(t, node->as.type_def.target);
            if (node->as.type_def.super_type) {
                t_put(t, " extends=");
                dump_node(t, node->as.type_def.super_type);
            }
            t_put(t, " params=");
            dump_names(t, node->as.type_def.type_params);
            if (node->has_type_pack) t_put(t, "...");
            t_char(t, ' ');
            dump_node(t, node->as.type_def.body);
            t_char(t, ')');
            break;

        case AST_TYPE_ALIAS:
            t_put(t, "(type-alias ");
            dump_str(t, node->as.type_alias.name);
            if (node->as.type_alias.incomplete) t_put(t, " incomplete");
            t_put(t, " params=");
            dump_names(t, node->as.type_alias.type_params);
            if (node->has_type_pack) t_put(t, "...");
            t_char(t, ' ');
            dump_node(t, node->as.type_alias.type);
            t_char(t, ')');
            break;

        case AST_ENUM_DEF:
            t_put(t, "(enum-def ");
            dump_node(t, node->as.enum_def.target);
            for (size_t i = 0; i < array_length(node->as.enum_def.items); i++) {
                EnumItem *item = (EnumItem *)array_get(node->as.enum_def.items, i);
                t_put(t, " (item ");
                dump_str(t, item->name);
                t_char(t, ' ');
                dump_node(t, item->value);
                t_char(t, ')');
            }
            t_char(t, ')');
            break;

        case AST_ARRAY_TYPE:
            t_put(t, "(array-type ");
            dump_node(t, node->as.array_type.element);
            t_put(t, " length=");
            t_size(t, node->as.array_type.length);
            t_put(t, " has=");
            t_char(t, node->as.array_type.has_length ? '1' : '0');
            t_char(t, ')');
            break;

        case AST_FUNC_TYPE:
            t_put(t, "(func-type ");
            dump_list(t, node->as.func_type.params);
            t_put(t, " moves=");
            for (size_t i = 0; i < array_length(node->as.func_type.params); i++)
                t_char(t, node->as.func_type.param_moves && *(bool *)array_get(node->as.func_type.param_moves, i) ? '1' : '0');




            t_char(t, ' ');
            dump_node(t, node->as.func_type.ret);
            t_char(t, ')');
            break;

        case AST_BIND:
            t_put(t, "(bind name=");
            dump_str(t, node->as.bind.name);
            t_char(t, ' ');
            dump_node(t, node->as.bind.type);
            t_char(t, ' ');
            dump_node(t, node->as.bind.value);
            t_char(t, ')');
            break;

        case AST_ASSIGN:
            t_put(t, node->as.assign.is_declaration ? "(declare " : "(assign ");
            dump_node(t, node->as.assign.target);
            t_char(t, ' ');
            dump_node(t, node->as.assign.value);
            t_char(t, ')');
            break;

        case AST_COMPOUND_ASSIGN:
            t_put(t, "(compound ");
            t_token(t, node->as.compound.op);
            t_char(t, ' ');
            dump_node(t, node->as.compound.target);
            t_char(t, ' ');
            dump_node(t, node->as.compound.value);
            t_char(t, ')');
            break;

        case AST_MEMBER_ASSIGN:
            if (node->as.member_assign.declared_type) {
                t_put(t, "typed ");
                dump_node(t, node->as.member_assign.declared_type);
                t_char(t, ' ');
            }
            t_put(t, node->as.member_assign.is_declaration ? "(member-declare " : "(member-assign ");
            dump_node(t, node->as.member_assign.target);
            t_put(t, " member=");
            dump_str(t, node->as.member_assign.member);
            t_put(t, " static=");
            t_char(t, node->as.member_assign.is_static ? '1' : '0');
            t_char(t, ' ');
            dump_node(t, node->as.member_assign.value);
            t_char(t, ')');
            break;

        case AST_MEMBER_ACCESS:
            t_put(t, "(member-access ");
            dump_node(t, node->as.member_access.object);
            t_put(t, " member=");
            dump_str(t, node->as.member_access.member);
            t_put(t, " static=");
            t_char(t, node->as.member_access.is_static ? '1' : '0');
            t_char(t, ')');
            break;

        case AST_CALL:
            t_put(t, "(call ");
            dump_node(t, node->as.call.callee);
            t_char(t, ' ');
            dump_list(t, node->as.call.args);
            t_char(t, ')');
            break;

        case AST_INDEX:
            t_put(t, "(index ");
            dump_node(t, node->as.index.target);
            t_char(t, ' ');
            dump_node(t, node->as.index.index);
            t_char(t, ')');
            break;

        case AST_TABLE_LITERAL:
            t_put(t, "(table ");
            dump_list(t, node->as.table.fields);
            t_char(t, ')');
            break;

        case AST_ARRAY_LITERAL:
            t_put(t, "(array ");
            dump_list(t, node->as.array.elements);
            t_put(t, " repeat=");
            dump_node(t, node->as.array.repeat);
            t_put(t, " count=");
            dump_node(t, node->as.array.count_expr);
            t_char(t, ')');
            break;

        case AST_INTERPOLATED_STRING:
            t_put(t, "(interp ");
            dump_list(t, node->as.interpolated.parts);
            t_char(t, ')');
            break;

        case AST_BINARY_EXPR:
            t_put(t, "(binary ");
            t_token(t, node->as.binary.op);
            t_char(t, ' ');
            dump_node(t, node->as.binary.left);
            t_char(t, ' ');
            dump_node(t, node->as.binary.right);
            t_char(t, ')');
            break;

        case AST_PACK_EXPANSION:
            t_put(t, "(expand ");
            dump_node(t, node->as.unary.operand);
            t_char(t, ')');
            break;
        case AST_UNARY_EXPR:
            t_put(t, "(unary ");
            t_token(t, node->as.unary.op);
            t_char(t, ' ');
            dump_node(t, node->as.unary.operand);
            t_char(t, ')');
            break;
        case AST_CONDITIONAL_EXPR:
            t_put(t, "(conditional ");
            dump_node(t, node->as.conditional.cond);
            t_char(t, ' ');
            dump_node(t, node->as.conditional.then_expr);
            t_char(t, ' ');
            dump_node(t, node->as.conditional.else_expr);
            t_char(t, ')');
            break;

        case AST_BOOL_LITERAL:
        case AST_NUMBER_LITERAL:
            t_put(t, node->kind == AST_BOOL_LITERAL ? "(bool " : "(number ");
            dump_text(t, node->as.literal.value ? node->as.literal.value : "",
                      node->as.literal.value ? node->as.literal.len : 0);
            t_put(t, " len=");
            t_size(t, node->as.literal.len);
            t_char(t, ')');
            break;

        case AST_STRING_LITERAL:
            t_put(t, "(string ");
            dump_text(t, node->as.literal.value ? node->as.literal.value : "",
                      node->as.literal.value ? node->as.literal.len : 0);
            t_put(t, " len=");
            t_size(t, node->as.literal.len);
            t_char(t, ')');
            break;

        case AST_CHAR_LITERAL:
            t_put(t, "(char ");
            dump_str(t, node->as.literal.value);
            t_char(t, ')');
            break;

        case AST_PATH:
            t_put(t, "(path global=");
            t_char(t, node->as.path.is_global ? '1' : '0');
            for (size_t i = 0; i < array_length(node->as.path.parts); i++) {
                PathSegment *seg = (PathSegment *)array_get(node->as.path.parts, i);
                t_put(t, " (seg ");
                dump_str(t, seg->name);
                t_put(t, " static=");
                t_char(t, seg->is_static ? '1' : '0');
                t_put(t, " args=");
                if (seg->type_args) dump_list(t, seg->type_args);
                else t_char(t, '-');
                t_char(t, ')');
            }
            t_char(t, ')');
            break;

        case AST_RETURN:
            t_put(t, "(return ");
            dump_node(t, node->as.ret.value);
            t_char(t, ')');
            break;

        case AST_BREAK:
            t_put(t, "(break)");
            break;

        case AST_CONTINUE:
            t_put(t, "(continue)");
            break;

        case AST_IF:
            t_put(t, "(if ");
            dump_node(t, node->as.if_stmt.cond);
            t_char(t, ' ');
            dump_node(t, node->as.if_stmt.then_branch);
            t_char(t, ' ');
            dump_node(t, node->as.if_stmt.else_branch);
            t_char(t, ')');
            break;

        case AST_WHILE:
            t_put(t, "(while ");
            dump_node(t, node->as.while_stmt.cond);
            t_char(t, ' ');
            dump_node(t, node->as.while_stmt.body);
            t_char(t, ')');
            break;

        case AST_FOR:
            t_put(t, "(for ");
            dump_node(t, node->as.for_stmt.init);
            t_char(t, ' ');
            dump_node(t, node->as.for_stmt.cond);
            t_char(t, ' ');
            dump_node(t, node->as.for_stmt.step);
            t_char(t, ' ');
            dump_node(t, node->as.for_stmt.body);
            t_char(t, ')');
            break;

        case AST_SWITCH:
            t_put(t, "(switch ");
            dump_node(t, node->as.switch_stmt.expr);
            t_char(t, ' ');
            dump_list(t, node->as.switch_stmt.cases);
            t_put(t, " default=");
            dump_node(t, node->as.switch_stmt.default_body);
            t_char(t, ')');
            break;

        case AST_CASE:
            t_put(t, "(case ");
            dump_node(t, node->as.case_stmt.value);
            t_put(t, " hi=");
            dump_node(t, node->as.case_stmt.range_hi);
            t_put(t, " guard=");
            dump_node(t, node->as.case_stmt.guard);
            t_char(t, ' ');
            dump_node(t, node->as.case_stmt.body);
            t_char(t, ')');
            break;

        case AST_NULL:
            t_put(t, "(null)");
            break;

        case AST_USE:
            t_put(t, "(use ");
            dump_str(t, node->as.use.path);
            t_char(t, ')');
            break;

        case AST_FUNC_LITERAL:
            t_put(t, "(func params=");
            dump_list(t, node->as.func.params);
            t_put(t, " captures=");
            dump_list(t, node->as.func.move_captures);


            t_put(t, " ret=");
            dump_node(t, node->as.func.ret_type);
            t_put(t, " type-params=");
            dump_names(t, node->as.func.type_params);
            if (node->has_type_pack) t_put(t, "...");
            t_char(t, ' ');
            dump_node(t, node->as.func.body);
            t_char(t, ')');
            break;

        case AST_EXTERN_BLOCK:
            t_put(t, "(extern-block ");
            dump_str(t, node->as.extern_block.name);
            t_char(t, ' ');
            dump_str(t, node->as.extern_block.library);
            t_char(t, ' ');
            dump_list(t, node->as.extern_block.declarations);
            t_char(t, ')');
            break;
        case AST_EXTERN_DEF:
            t_put(t, "(extern name=");
            dump_str(t, node->as.extern_def.name);
            if (node->as.extern_def.c_variadic) t_put(t, " variadic");
            t_char(t, ' ');
            dump_list(t, node->as.extern_def.params);
            t_char(t, ' ');
            dump_node(t, node->as.extern_def.ret_type);
            t_char(t, ')');
            break;

        case AST_PARAM:
            t_put(t, "(param name=");
            dump_str(t, node->as.param.name);
            t_put(t, node->as.param.moves ? " move=1" : " move=0");


            t_char(t, ' ');
            dump_node(t, node->as.param.type);
            if (node->as.param.default_value) {
                t_put(t, " default=");
                dump_node(t, node->as.param.default_value);
            }
            t_char(t, ')');
            break;

        case AST_KIND_COUNT:
            t_put(t, "(bad)");
            break;
    }
}

char *ast_dump(Arena *arena, const ASTNode *node) {
    Text t = { arena, NULL, 0, 0 };
    dump_node(&t, node);
    if (!t.buf) t_put(&t, "");
    return t.buf;
}

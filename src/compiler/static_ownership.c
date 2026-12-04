#include <string.h>
#include "compiler/static_ownership.h"

/* Binding capabilities only. No allocation identities, loan graph or lifetime
   constraints: a reference is readable even after its owner hands off. */
typedef struct { Symbol *symbol; unsigned state; } Binding;
typedef struct {
    Sema *sema;
    Array *bindings;
    Array *checked;
    ASTNode *function;
    unsigned conditional_depth;
    Array *loop_breaks;
    Array *loop_continues;
} Ownership;

static bool owns(unsigned state) { return state == VALUE_OWNED || state == VALUE_MANUAL; }
static void error(Ownership *o, ASTNode *node, const char *message) {
    diag_error(o->sema->diag, node->token, "%s", message);
    o->sema->had_error = true;
}
static Symbol *local_symbol(ASTNode *node) {
    if (!node || node->kind != AST_PATH || array_length(node->as.path.parts) != 1) return NULL;
    return node->sym;
}
static Binding *binding(Ownership *o, Symbol *symbol) {
    for (size_t i = array_length(o->bindings); i > 0; i--) {
        Binding *b = array_get(o->bindings, i - 1);
        if (b->symbol == symbol) return b;
    }
    return NULL;
}
static unsigned state(Ownership *o, Symbol *symbol) {
    Binding *b = binding(o, symbol);
    return b ? b->state : VALUE_REFERENCE;
}
static void bind(Ownership *o, Symbol *symbol, unsigned value) {
    if (!symbol || !type_owns_value(symbol->type)) return;
    Binding *b = binding(o, symbol);
    if (b) b->state = value;
    else { Binding fresh = {symbol, value}; array_push(o->bindings, &fresh); }
    if (owns(value)) {
        symbol->owning_binding = true;
        if (value == VALUE_MANUAL) symbol->manual_binding = true;
    }
}
static Array *copy_bindings(Array *from) {
    Array *copy = array_new(sizeof(Binding));
    if (from->length) array_append(copy, from->buffer, from->length);
    return copy;
}

static unsigned expression(Ownership *, ASTNode *);
static unsigned merge_state(unsigned, unsigned);
static bool statement(Ownership *, ASTNode *);
static void check_function(Ownership *, ASTNode *);

static bool is_move(ASTNode *node) {
    return node && node->kind == AST_UNARY_EXPR && node->as.unary.op.length == 4 &&
           memcmp(node->as.unary.op.start, "move", 4) == 0;
}

static void consume(Ownership *o, ASTNode *node, unsigned value) {
    if (!node || !type_is_tagged(node->type) || value == VALUE_SHARED) return;
    if (!type_owns_value(node->type) || !owns(value)) {
        error(o, node, "ownership requires an owning binding, a fresh value, or explicit move extraction");
        return;
    }
    node->sema.transfers = true;
    Symbol *symbol = local_symbol(node);
    if (symbol) {
        Binding *b = binding(o, symbol);
        if (b) b->state = VALUE_REFERENCE;
        node->sema.move_source = symbol;
        if (o->conditional_depth) symbol->conditional_cleanup = true;
    }
}

static void consume_as(Ownership *o, ASTNode *node, unsigned value, Type *target) {
    Type *actual = node ? node->type : NULL;
    if (actual && actual->referent) actual = actual->referent;
    if (target && !target->referent && target->kind == TYPE_OBJ && actual != target &&
        type_is_subtype(actual, target) && value != VALUE_SHARED) {
        error(o, node, "owning base storage cannot erase a derived destructor type; use ref<Base> and a concrete owner");
        return;
    }
    if (target == o->sema->types.object && node && node->type && node->type != target &&
        value != VALUE_SHARED) {
        error(o, node, "owning storage cannot erase its concrete destructor type; use a concrete type or ref<object>");
        return;
    }
    consume(o, node, value);
}

static unsigned extraction(Ownership *o, ASTNode *node) {
    ASTNode *source = node->as.unary.operand;
    Symbol *symbol = local_symbol(source);
    if (symbol && !symbol->is_global) {
        unsigned value = expression(o, source);
        consume(o, source, value);
        node->sema.move_source = symbol;
        return owns(value) ? VALUE_OWNED : VALUE_REFERENCE;
    }
    Type *slot = source ? source->type : NULL;
    expression(o, source);
    if (!source || (source->kind != AST_PATH && source->kind != AST_MEMBER_ACCESS && source->kind != AST_INDEX)) {
        error(o, node, "move extraction requires an owning local, field, global or array slot");
        return VALUE_REFERENCE;
    }
    if (!type_owns_value(slot)) {
        error(o, node, "cannot extract ownership from reference storage");
        return VALUE_REFERENCE;
    }
    return VALUE_OWNED;
}

static unsigned expression(Ownership *o, ASTNode *node) {
    if (!node) return VALUE_INLINE;
    unsigned result = type_is_tagged(node->type) ? VALUE_REFERENCE : VALUE_INLINE;
    if (is_move(node)) {
        result = extraction(o, node);
    } else switch (node->kind) {
    case AST_PATH: {
        Symbol *symbol = local_symbol(node);
        if (node->sym && node->sym->native_id >= 0 && !node->sema.bound_method)
            result = VALUE_SHARED; /* native callable values are program-owned constants */
        else if (symbol && symbol->kind == SYM_TYPE) result = VALUE_SHARED;
        else if (symbol && symbol->kind == SYM_FUNC) result = VALUE_SHARED;
        else if (symbol && !symbol->is_global) result = state(o, symbol);
        else if (symbol && symbol->is_global && symbol->type && symbol->type->kind == TYPE_FUNC &&
                 symbol->init && symbol->init->kind == AST_FUNC_LITERAL && !array_length(symbol->init->sema.upvalues))
            result = VALUE_SHARED;
        break;
    }
    case AST_EXTERN_DEF:
    case AST_STRING_LITERAL:
    case AST_NULL:
        result = VALUE_SHARED;
        break;
    case AST_ARRAY_LITERAL: {
        Type *element = node->type ? node->type->base : NULL;
        if (node->as.array.repeat) {
            unsigned value = expression(o, node->as.array.repeat);
            expression(o, node->as.array.count_expr);
            if (type_owns_value(element) && value != VALUE_SHARED) {
                if (!node->sema.count_const || node->sema.count > 1)
                    error(o, node, "owning heap repetition requires independent copies; use ref<T> for repeated references");
                if (!node->sema.count_const || node->sema.count) consume_as(o, node->as.array.repeat, value, element);
            }
        } else for (size_t i = 0; i < array_length(node->as.array.elements); i++) {
            ASTNode *item = *(ASTNode **)array_get(node->as.array.elements, i);
            unsigned value = expression(o, item);
            if (type_owns_value(element)) consume_as(o, item, value, element);
        }
        result = node->type && node->type->kind == TYPE_ARRAY
            ? (node->sema.manual_alloc ? VALUE_MANUAL : VALUE_OWNED) : VALUE_INLINE;
        break;
    }
    case AST_TABLE_LITERAL: {
        Type *type = node->type;
        for (size_t i = 0; type && type->members && i < array_length(type->members->symbols); i++) {
            Symbol *field = *(Symbol **)array_get(type->members->symbols, i);
            if (field->is_static || field->is_global || field->kind == SYM_TYPE) continue;
            ASTNode *value = ast_table_field_value(node, field);
            if (!value) value = field->init;
            if (!value) continue;
            unsigned kind = expression(o, value);
            if (type_owns_value(field->type)) consume_as(o, value, kind, field->type);
        }
        result = node->sema.manual_alloc ? VALUE_MANUAL : VALUE_OWNED;
        break;
    }
    case AST_FUNC_LITERAL:
        for (size_t i = 0; i < array_length(node->as.func.move_captures); i++) {
            ASTNode *capture = *(ASTNode **)array_get(node->as.func.move_captures, i);
            unsigned value = expression(o, capture);
            consume(o, capture, value);
        }
        check_function(o, node);
        result = array_length(node->sema.upvalues) ? VALUE_OWNED : VALUE_SHARED;
        break;
    case AST_CALL: {
        Array *args = node->as.call.args;
        if (node->sema.builtin == BUILTIN_THREAD_SPAWN || node->sema.builtin == BUILTIN_CALLBACK_NEW) {
            for (size_t i = 0; i < array_length(args); i++) {
                ASTNode *argument = *(ASTNode **)array_get(args, i);
                unsigned value = expression(o, argument);
                consume_as(o, argument, value, node->as.call.callee->type->params[i]);
            }
            result = VALUE_OWNED;
            break;
        }
        if (node->sema.builtin == BUILTIN_REFERENCE) {
            if (array_length(args)) expression(o, *(ASTNode **)array_get(args, 0));
            result = VALUE_REFERENCE;
            break;
        }
        if (node->sema.builtin == BUILTIN_MALLOC_STRING) { result = VALUE_MANUAL; break; }
        if (node->sema.builtin == BUILTIN_FREE) {
            if (array_length(args)) {
                ASTNode *argument = *(ASTNode **)array_get(args, 0);
                Type *type = argument->type;
                unsigned value = expression(o, argument);
                if (type && type->kind == TYPE_OBJ && (type->referent || !owns(value))) {
                    Type *base = type->referent ? type->referent : type;
                    for (size_t t = 0; t < array_length(o->sema->types.all); t++) {
                        Type *derived = *(Type **)array_get(o->sema->types.all, t);
                        if (!derived->referent && derived != base && type_is_subtype(derived, base)) {
                            error(o, argument, "cannot free a polymorphic base reference; free its concrete owner");
                            break;
                        }
                    }
                }
                /* A raw reference free is unsafe manual code; it cannot cancel
                   an unrelated automatic binding's cleanup. */
                if (owns(value)) consume(o, argument, value);
            }
            result = VALUE_INLINE;
            break;
        }
        if (node->sema.builtin >= BUILTIN_ARRAY_PUSH && node->sema.builtin <= BUILTIN_ARRAY_SWAP) {
            expression(o, node->as.call.callee);
            Type *array = node->as.call.callee->type;
            for (size_t i = 0; i < array_length(args); i++) {
                ASTNode *argument = *(ASTNode **)array_get(args, i);
                unsigned value = expression(o, argument);
                if ((node->sema.builtin == BUILTIN_ARRAY_PUSH || node->sema.builtin == BUILTIN_ARRAY_INSERT) &&
                    i + 1 == array_length(args) && array && type_owns_value(array->base)) consume_as(o, argument, value, array->base);
            }
        } else {
            if (!ast_call_shares_receiver(node)) expression(o, node->as.call.callee);
            Type *signature = node->as.call.callee->type;
            for (size_t i = 0; i < array_length(args); i++) {
                ASTNode *argument = *(ASTNode **)array_get(args, i);
                unsigned value = expression(o, argument);
                if (type_param_moves(signature, i)) consume_as(o, argument, value, signature->params[i]);
            }
        }
        result = type_owns_value(node->type) ? VALUE_OWNED : result;
        break;
    }
    case AST_CONDITIONAL_EXPR: {
        expression(o, node->as.conditional.cond);
        Array *before = o->bindings;
        o->bindings = copy_bindings(before);
        unsigned left = expression(o, node->as.conditional.then_expr);
        Array *lhs = o->bindings;
        o->bindings = copy_bindings(before);
        unsigned right = expression(o, node->as.conditional.else_expr);
        for (size_t i = 0; i < before->length; i++) {
            Binding *b = array_get(before, i), *l = array_get(lhs, i), *r = array_get(o->bindings, i);
            if (owns(l->state) != owns(r->state)) b->symbol->conditional_cleanup = true;
            b->state = merge_state(l->state, r->state);
        }
        array_destroy(lhs);
        array_destroy(o->bindings);
        o->bindings = before;
        if ((node->as.conditional.then_expr->sema.produces_owner || left == VALUE_SHARED) &&
            (node->as.conditional.else_expr->sema.produces_owner || right == VALUE_SHARED)) {
            node->as.conditional.then_expr->sema.transfers = owns(left);
            node->as.conditional.else_expr->sema.transfers = owns(right);
            result = VALUE_OWNED;
        }
        break;
    }
    case AST_MEMBER_ACCESS:
        expression(o, node->as.member_access.object);
        break;
    case AST_INDEX:
        expression(o, node->as.index.target);
        expression(o, node->as.index.index);
        break;
    case AST_BINARY_EXPR: {
        expression(o, node->as.binary.left);
        Token op = node->as.binary.op;
        bool conditional = (op.length == 3 && memcmp(op.start, "and", 3) == 0) ||
            (op.length == 2 && memcmp(op.start, "or", 2) == 0);
        Array *before = o->bindings;
        if (conditional) { o->bindings = copy_bindings(before); o->conditional_depth++; }
        expression(o, node->as.binary.right);
        if (conditional) {
            for (size_t i = 0; i < before->length; i++) {
                Binding *binding = array_get(before, i), *after = array_get(o->bindings, i);
                if (owns(binding->state) != owns(after->state)) binding->symbol->conditional_cleanup = true;
                if (!owns(after->state)) binding->state = VALUE_REFERENCE;
            }
            array_destroy(o->bindings); o->bindings = before; o->conditional_depth--;
        }
        if (node->type && node->type->kind == TYPE_STRING) result = VALUE_OWNED;
        break;
    }
    case AST_UNARY_EXPR:
        expression(o, node->as.unary.operand);
        break;
    case AST_INTERPOLATED_STRING:
        for (size_t i = 0; i < array_length(node->as.interpolated.parts); i++)
            expression(o, *(ASTNode **)array_get(node->as.interpolated.parts, i));
        result = VALUE_OWNED;
        break;
    default: break;
    }
    if (node->sema.bound_method) result = VALUE_OWNED;
    node->sema.produces_owner = owns(result) && (node->sema.bound_method || is_move(node) ||
        node->kind == AST_TABLE_LITERAL || node->kind == AST_ARRAY_LITERAL ||
        node->kind == AST_CALL || node->kind == AST_INTERPOLATED_STRING ||
        node->kind == AST_BINARY_EXPR || node->kind == AST_CONDITIONAL_EXPR || node->kind == AST_FUNC_LITERAL);
    node->sema.ownership_kind = result;
    return result;
}

static void join(Ownership *o, Array *before, Array *left, bool lf, Array *right, bool rf) {
    for (size_t i = 0; i < before->length; i++) {
        Binding *b = array_get(before, i), *l = array_get(left, i), *r = array_get(right, i);
        if (owns(l->state) != owns(r->state)) b->symbol->conditional_cleanup = true;
        b->state = !lf ? r->state : !rf ? l->state :
            merge_state(l->state, r->state);
    }
    array_destroy(left);
    array_destroy(right);
    o->bindings = before;
}

static unsigned merge_state(unsigned left, unsigned right) {
    if (left == right) return left;
    if ((owns(left) || left == VALUE_SHARED) && (owns(right) || right == VALUE_SHARED)) return VALUE_OWNED;
    return VALUE_REFERENCE;
}

static void merge_bindings(Array *into, Array *other, size_t count) {
    for (size_t i = 0; i < count; i++) {
        Binding *left = array_get(into, i), *right = array_get(other, i);
        if (owns(left->state) != owns(right->state) && left->state != VALUE_SHARED && right->state != VALUE_SHARED)
            left->symbol->conditional_cleanup = true;
        left->state = merge_state(left->state, right->state);
    }
}

static bool statement(Ownership *o, ASTNode *node) {
    if (!node) return true;
    switch (node->kind) {
    case AST_PROGRAM:
    case AST_BLOCK: {
        Array *statements = node->kind == AST_BLOCK ? node->as.block.stmts : node->as.program.stmts;
        bool falls = true;
        for (size_t i = 0; i < array_length(statements); i++) {
            ASTNode *child = *(ASTNode **)array_get(statements, i);
            if (falls) falls = statement(o, child);
        }
        return falls;
    }
    case AST_BIND:
    case AST_ASSIGN: {
        ASTNode *value = node->kind == AST_BIND ? node->as.bind.value : node->as.assign.value;
        Symbol *symbol = node->sym;
        unsigned kind = expression(o, value);
        bool declaration = node->kind == AST_BIND || node->as.assign.is_declaration;
        ASTNode *target = node->kind == AST_ASSIGN ? node->as.assign.target : NULL;
        bool storage = target && (target->kind == AST_INDEX || (target->kind == AST_PATH && array_length(target->as.path.parts) > 1));
        if (!storage && !(symbol && symbol->is_global) && local_symbol(value) && owns(kind) && (declaration || !symbol || !symbol->owning_binding)) kind = VALUE_REFERENCE;
        if (storage) {
            Type *type = target->type;
            if (type_owns_value(type)) consume_as(o, value, kind, type);
        } else if (symbol && type_owns_value(symbol->type)) {
            if (symbol->is_global) {
                if (declaration && kind == VALUE_MANUAL) { symbol->manual_binding = true; symbol->owning_binding = true; }
                if (declaration && kind == VALUE_REFERENCE) symbol->type = type_reference(&o->sema->types, symbol->type);
                else consume_as(o, value, kind, symbol->type);
            } else if (owns(kind)) {
                consume_as(o, value, kind, symbol->type);
                bind(o, symbol, kind);
            } else if (declaration) {
                if (node->kind == AST_BIND && node->as.bind.type && kind == VALUE_REFERENCE)
                    error(o, node, "an explicit owning binding needs an owning initializer; use ref<T> for an alias");
                bind(o, symbol, kind == VALUE_SHARED ? VALUE_SHARED : VALUE_REFERENCE);
            } else if (symbol->owning_binding && kind != VALUE_SHARED) {
                error(o, node, "cannot replace an owning binding with a reference; extract or copy the value");
            } else if (!symbol->owning_binding) bind(o, symbol, kind);
        }
        return true;
    }
    case AST_MEMBER_ASSIGN: {
        unsigned kind = expression(o, node->as.member_assign.value);
        if (node->sym && type_owns_value(node->sym->type)) consume_as(o, node->as.member_assign.value, kind, node->sym->type);
        return true;
    }
    case AST_RETURN: {
        unsigned kind = expression(o, node->as.ret.value);
        if (o->function && o->function->type && type_owns_value(o->function->type->ret))
            consume_as(o, node->as.ret.value, kind, o->function->type->ret);
        return false;
    }
    case AST_IF: {
        expression(o, node->as.if_stmt.cond);
        if (node->as.if_stmt.cond->sema.policy_constant)
            return statement(o, strcmp(node->as.if_stmt.cond->as.literal.value, "0") ?
                node->as.if_stmt.then_branch : node->as.if_stmt.else_branch);
        o->conditional_depth++;
        Array *before = o->bindings;
        o->bindings = copy_bindings(before);
        bool lf = statement(o, node->as.if_stmt.then_branch);
        Array *left = o->bindings;
        o->bindings = copy_bindings(before);
        bool rf = statement(o, node->as.if_stmt.else_branch);
        join(o, before, left, lf, o->bindings, rf);
        o->conditional_depth--;
        return lf || rf;
    }
    case AST_WHILE:
    case AST_FOR: {
        bool for_loop = node->kind == AST_FOR;
        if (for_loop) statement(o, node->as.for_stmt.init);
        ASTNode *condition = for_loop ? node->as.for_stmt.cond : node->as.while_stmt.cond;
        ASTNode *body = for_loop ? node->as.for_stmt.body : node->as.while_stmt.body;
        Array *entry = o->bindings;
        Array *fixed = copy_bindings(entry);
        Array *exits = NULL;
        Array *saved_breaks = o->loop_breaks, *saved_continues = o->loop_continues;
        o->conditional_depth++;
        for (unsigned iteration = 0; iteration < 3; iteration++) {
            o->bindings = copy_bindings(fixed);
            expression(o, condition);
            bool always = condition && ((condition->kind == AST_NUMBER_LITERAL && strcmp(condition->as.literal.value, "0")) ||
                (condition->kind == AST_BOOL_LITERAL && !strcmp(condition->as.literal.value, "true")));
            bool can_exit = condition && !always;
            if (can_exit) {
                if (!exits) exits = copy_bindings(o->bindings);
                else merge_bindings(exits, o->bindings, entry->length);
            }
            o->loop_breaks = array_new(sizeof(Array *));
            o->loop_continues = array_new(sizeof(Array *));
            bool falls = statement(o, body);
            if (falls) {
                Array *back = copy_bindings(o->bindings);
                array_push(o->loop_continues, &back);
            }
            array_destroy(o->bindings);
            Array *next = copy_bindings(entry);
            for (size_t i = 0; i < o->loop_continues->length; i++) {
                Array *back = *(Array **)array_get(o->loop_continues, i);
                o->bindings = back;
                if (for_loop) statement(o, node->as.for_stmt.step);
                merge_bindings(next, o->bindings, entry->length);
                array_destroy(o->bindings);
            }
            for (size_t i = 0; i < o->loop_breaks->length; i++) {
                Array *exit = *(Array **)array_get(o->loop_breaks, i);
                if (!exits) exits = copy_bindings(exit);
                else merge_bindings(exits, exit, entry->length);
                array_destroy(exit);
            }
            array_destroy(o->loop_breaks);
            array_destroy(o->loop_continues);
            bool changed = false;
            for (size_t i = 0; i < entry->length; i++)
                if (((Binding *)array_get(fixed, i))->state != ((Binding *)array_get(next, i))->state) changed = true;
            array_destroy(fixed);
            fixed = next;
            if (!changed) break;
        }
        o->loop_breaks = saved_breaks; o->loop_continues = saved_continues;
        o->conditional_depth--;
        if (exits) {
            for (size_t i = 0; i < entry->length; i++) *(Binding *)array_get(entry, i) = *(Binding *)array_get(exits, i);
            array_destroy(exits);
        }
        array_destroy(fixed);
        o->bindings = entry;
        return exits != NULL;
    }
    case AST_COMPOUND_ASSIGN:
        expression(o, node->as.compound.target);
        expression(o, node->as.compound.value);
        return true;
    case AST_SWITCH: {
        expression(o, node->as.switch_stmt.expr);
        Array *before = o->bindings;
        Array *merged = NULL;
        bool any_falls = false;
        o->conditional_depth++;
        size_t count = array_length(node->as.switch_stmt.cases);
        for (size_t i = 0; i <= count; i++) {
            o->bindings = copy_bindings(before);
            ASTNode *body = node->as.switch_stmt.default_body;
            if (i < count) {
                ASTNode *item = *(ASTNode **)array_get(node->as.switch_stmt.cases, i);
                expression(o, item->as.case_stmt.value);
                expression(o, item->as.case_stmt.range_hi);
                expression(o, item->as.case_stmt.guard);
                body = item->as.case_stmt.body;
            }
            bool falls = statement(o, body);
            if (!merged) merged = copy_bindings(o->bindings);
            else for (size_t j = 0; j < before->length; j++) {
                Binding *left = array_get(merged, j), *right = array_get(o->bindings, j);
                if (owns(left->state) != owns(right->state)) left->symbol->conditional_cleanup = true;
                if (falls && !owns(right->state)) left->state = VALUE_REFERENCE;
            }
            any_falls |= falls;
            array_destroy(o->bindings);
        }
        for (size_t i = 0; i < before->length; i++)
            *(Binding *)array_get(before, i) = *(Binding *)array_get(merged, i);
        array_destroy(merged);
        o->bindings = before;
        o->conditional_depth--;
        return any_falls;
    }
    case AST_BREAK:
    case AST_CONTINUE: {
        Array *target = node->kind == AST_BREAK ? o->loop_breaks : o->loop_continues;
        if (target) { Array *snapshot = copy_bindings(o->bindings); array_push(target, &snapshot); }
        return false;
    }
    case AST_TYPE_DEF: {
        Type *type = node->type;
        size_t count = type && type->is_template ? array_length(type->instances) : 1;
        for (size_t i = 0; i < count; i++) {
            Type *instance = type && type->is_template ? *(Type **)array_get(type->instances, i) : type;
            if (!instance || !instance->members) continue;
            ASTNode *body = type && type->is_template ? instance->inst_body : node->as.type_def.body;
            if (body) for (size_t j = 0; j < array_length(body->as.table.fields); j++) {
                ASTNode *field = *(ASTNode **)array_get(body->as.table.fields, j);
                if (field->kind == AST_MEMBER_ASSIGN && field->as.member_assign.is_static)
                    statement(o, field);
            }
            for (size_t j = 0; j < array_length(instance->members->symbols); j++) {
                Symbol *member = *(Symbol **)array_get(instance->members->symbols, j);
                if (member->init && member->init->kind == AST_FUNC_LITERAL) check_function(o, member->init);
            }
        }
        return true;
    }
    case AST_PACKED_DEF: {
        ASTNode *body = node->as.packed_def.body;
        if (body) for (size_t i = 0; i < array_length(body->as.table.fields); i++) {
            ASTNode *field = *(ASTNode **)array_get(body->as.table.fields, i);
            if (field->kind == AST_MEMBER_ASSIGN && field->as.member_assign.is_static)
                statement(o, field);
        }
        return true;
    }
    case AST_USE:
    case AST_ENUM_DEF:
    case AST_TYPE_ALIAS:
    case AST_EXTERN_DEF:
        return true;
    default:
        expression(o, node);
        return true;
    }
}

static void check_function(Ownership *outer, ASTNode *function) {
    if (!function || !function->type || (function->as.func.type_params && !function->sema.type_args)) {
        if (function) for (size_t i = 0; i < array_length(function->sema.insts); i++)
            check_function(outer, *(ASTNode **)array_get(function->sema.insts, i));
        return;
    }
    for (size_t i = 0; i < outer->checked->length; i++)
        if (*(ASTNode **)array_get(outer->checked, i) == function) return;
    array_push(outer->checked, &function);
    Ownership o = {.sema = outer->sema, .bindings = array_new(sizeof(Binding)),
        .checked = outer->checked, .function = function};
    for (size_t i = 0; i < array_length(function->as.func.params); i++) {
        ASTNode *parameter = *(ASTNode **)array_get(function->as.func.params, i);
        bind(&o, parameter->sym, type_param_moves(function->type, i) ? VALUE_OWNED : VALUE_REFERENCE);
    }
    for (size_t i = 0; i < array_length(function->as.func.move_captures); i++) {
        ASTNode *capture = *(ASTNode **)array_get(function->as.func.move_captures, i);
        bind(&o, capture->sym, VALUE_OWNED);
    }
    statement(&o, function->as.func.body);
    array_destroy(o.bindings);
}

void static_ownership_check(Sema *sema) {
    Ownership o = {.sema = sema, .bindings = array_new(sizeof(Binding)),
        .checked = array_new(sizeof(ASTNode *))};
    for (size_t i = 0; i < array_length(sema->programs); i++) {
        ProgramUnit *unit = *(ProgramUnit **)array_get(sema->programs, i);
        diag_set_source(sema->diag, unit->file, unit->source);
        statement(&o, unit->program);
    }
    array_destroy(o.bindings);
    array_destroy(o.checked);
}

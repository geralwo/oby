#include <string.h>
#include "compiler/concurrency.h"

#define PARAMETER_COMPLETE (UINT32_C(1) << 31)
#define PARAMETER_CHECKING (UINT32_C(1) << 30)
typedef struct { Symbol *symbol; } ParameterAlias;
typedef struct {
    Sema *sema;
    ASTNode *function;
    Symbol *parameter;
    Array *aliases;
    uint32_t effects;
    size_t reads;
    bool changed, failed, strict, group;
} Loans;

static bool alias(Loans *loans, Symbol *symbol) {
    if (!symbol) return false;
    if (symbol == loans->parameter) return true;
    for (size_t i = 0; i < array_length(loans->aliases); i++)
        if (((ParameterAlias *)array_get(loans->aliases, i))->symbol == symbol) return true;
    return false;
}
static void add_alias(Loans *loans, Symbol *symbol) {
    if (!symbol || alias(loans, symbol)) return;
    ParameterAlias value = {symbol};
    if (!loans->aliases || array_push(loans->aliases, &value) != 0) loans->failed = true;
    else loans->changed = true;
}
static bool lender(Loans *loans, ASTNode *node) {
    if (!node) return false;
    switch (node->kind) {
    case AST_PATH:
        if (alias(loans, node->sym)) return true;
        for (size_t i = 0; i < array_length(node->sema.syms); i++)
            if (alias(loans, *(Symbol **)array_get(node->sema.syms, i))) return true;
        return false;
    case AST_MEMBER_ACCESS: return lender(loans, node->as.member_access.object);
    case AST_INDEX: return lender(loans, node->as.index.target);
    case AST_UNARY_EXPR: return lender(loans, node->as.unary.operand);
    case AST_CONDITIONAL_EXPR:
        return lender(loans, node->as.conditional.then_expr) || lender(loans, node->as.conditional.else_expr);
    default: return false;
    }
}
static bool expression(Loans *, ASTNode *);
static uint32_t parameter_effects(Sema *, ASTNode *, size_t, bool);
const Type *concurrency_argument_storage(const Sema *sema, ASTNode *call, size_t index) {
    if (!call || call->kind != AST_CALL || index >= array_length(call->as.call.args)) return NULL;
    Type *signature = call->as.call.callee->type;
    if (call->sema.builtin >= BUILTIN_ARRAY_PUSH && call->sema.builtin <= BUILTIN_ARRAY_SWAP) {
        bool element = (call->sema.builtin == BUILTIN_ARRAY_PUSH && index == 0) ||
            (call->sema.builtin == BUILTIN_ARRAY_INSERT && index == 1);
        return element && signature && signature->kind == TYPE_ARRAY ? signature->base : sema->types.int_type;
    }
    return signature && signature->kind == TYPE_FUNC && index < signature->param_count ? signature->params[index] : NULL;
}
static bool stored(Loans *loans, ASTNode *node, const Type *type) {
    bool result = expression(loans, node);
    uint32_t shape = concurrency_transfer_requirements(type);
    if (!shape) return false;
    bool related = result || ((!type || (shape & CONCURRENCY_TRANSFER_BORROWED)) && lender(loans, node));
    if (node && loans->strict && (shape & CONCURRENCY_TRANSFER_BORROWED) && !related)
        loans->effects |= CONCURRENCY_PARAMETER_UNKNOWN;
    return related;
}
static void expression_child(ASTNode *node, void *context) { (void)expression(context, node); }
static const Type *field_type(ASTNode *table, ASTNode *field) {
    const char *name = field->kind == AST_BIND ? field->as.bind.name :
        field->kind == AST_MEMBER_ASSIGN ? field->as.member_assign.member : NULL;
    if (!name && field->kind == AST_ASSIGN && field->as.assign.target->kind == AST_PATH) {
        Array *parts = field->as.assign.target->as.path.parts;
        if (array_length(parts)) name = ((PathSegment *)array_get(parts, parts->length - 1))->name;
    }
    Symbol *member = name && table->type && table->type->members ? scope_lookup_local(table->type->members, name) : NULL;
    return member ? member->type : NULL;
}
static bool expression_raw(Loans *loans, ASTNode *node) {
    if (!node || loans->failed) return false;
    switch (node->kind) {
    case AST_PATH: case AST_MEMBER_ACCESS: case AST_INDEX:
        ast_for_each_child(node, loans, expression_child);
        if (lender(loans, node)) {
            loans->effects |= CONCURRENCY_PARAMETER_READ;
            loans->reads++;
            if (node->sema.bound_method) loans->effects |= CONCURRENCY_PARAMETER_RETAIN;
            return concurrency_transfer_requirements(node->type) != 0;
        }
        return false;
    case AST_UNARY_EXPR: {
        bool value = expression(loans, node->as.unary.operand);
        if (value && node->as.unary.op.length == 4 && !memcmp(node->as.unary.op.start, "move", 4))
            loans->effects |= CONCURRENCY_PARAMETER_CONSUME;
        return concurrency_transfer_requirements(node->type) && (value || lender(loans, node));
    }
    case AST_FUNC_LITERAL:
        for (size_t i = 0; i < array_length(node->sema.upvalues); i++)
            if (alias(loans, *(Symbol **)array_get(node->sema.upvalues, i)))
                loans->effects |= CONCURRENCY_PARAMETER_RETAIN;
        return false;
    case AST_CALL: {
        if ((node->sema.builtin >= BUILTIN_ATOMIC_NEW && node->sema.builtin <= BUILTIN_CHANNEL_CLOSE) ||
            (node->sema.builtin >= BUILTIN_CHANNEL_STATUS && node->sema.builtin <= BUILTIN_CHANNEL_UNSENT)) {
            for (size_t i = 0; i < array_length(node->as.call.args); i++)
                expression(loans, *(ASTNode **)array_get(node->as.call.args, i));
            return false; /* Inline result or a distinct owning handle; never a loan. */
        }
        if (node->sema.builtin >= BUILTIN_CHANNEL_SEND && node->sema.builtin <= BUILTIN_CHANNEL_TRY_RECEIVE) {
            bool send = node->sema.builtin == BUILTIN_CHANNEL_SEND || node->sema.builtin == BUILTIN_CHANNEL_TRY_SEND;
            for (size_t i = 0; i < array_length(node->as.call.args); i++)
                if (expression(loans, *(ASTNode **)array_get(node->as.call.args, i)) && send && i == 1)
                    loans->effects |= CONCURRENCY_PARAMETER_CONSUME;
            return false;
        }
        bool receiver = !ast_call_shares_receiver(node) && expression(loans, node->as.call.callee);
        bool result = false, supplied = receiver;
        ASTNode *target = concurrency_callable_implementation(loans->sema, node->as.call.callee);
        if (receiver && !target && node->sema.builtin == BUILTIN_NONE) loans->effects |= CONCURRENCY_PARAMETER_UNKNOWN;
        bool array_operation = node->sema.builtin >= BUILTIN_ARRAY_PUSH && node->sema.builtin <= BUILTIN_ARRAY_SWAP;
        if (array_operation && receiver) {
            Type *type = node->as.call.callee->type;
            bool inline_swap = node->sema.builtin == BUILTIN_ARRAY_SWAP && type && type->kind == TYPE_ARRAY &&
                !concurrency_transfer_requirements(type->base);
            loans->effects |= CONCURRENCY_PARAMETER_READ | (inline_swap ? CONCURRENCY_PARAMETER_WRITE_INLINE : CONCURRENCY_PARAMETER_WRITE_GRAPH);
            result = concurrency_transfer_requirements(node->type) != 0;
        }
        for (size_t i = 0; i < array_length(node->as.call.args); i++) {
            ASTNode *argument = *(ASTNode **)array_get(node->as.call.args, i);
            const Type *type = concurrency_argument_storage(loans->sema, node, i);
            bool related = stored(loans, argument, type);
            supplied |= related;
            if (node->sema.builtin == BUILTIN_REFERENCE) { result |= lender(loans, argument); continue; }
            if (!related) continue;
            if (array_operation) loans->effects |= CONCURRENCY_PARAMETER_RETAIN;
            else if (node->sema.builtin == BUILTIN_FREE) loans->effects |= CONCURRENCY_PARAMETER_CONSUME;
            else {
                uint32_t effects = loans->group ? concurrency_scoped_borrows(loans->sema, node->as.call.callee) :
                    parameter_effects(loans->sema, node->as.call.callee, i, loans->strict);
                loans->effects |= effects & ~CONCURRENCY_PARAMETER_RETURN_ALIAS;
                if (effects & (CONCURRENCY_PARAMETER_RETURN_ALIAS | CONCURRENCY_PARAMETER_UNKNOWN)) result = true;
            }
        }
        if (loans->strict && !supplied &&
            (concurrency_callable_body_effects(loans->sema, node->as.call.callee) & CONCURRENCY_REFERENCE_MEMORY) &&
            node->sema.builtin == BUILTIN_NONE)
            loans->effects |= CONCURRENCY_PARAMETER_UNKNOWN;
        return result && concurrency_transfer_requirements(node->type);
    }
    case AST_CONDITIONAL_EXPR: {
        expression(loans, node->as.conditional.cond);
        bool left = expression(loans, node->as.conditional.then_expr);
        bool right = expression(loans, node->as.conditional.else_expr);
        return concurrency_transfer_requirements(node->type) && (left || right || lender(loans, node));
    }
    case AST_ARRAY_LITERAL:
        for (size_t i = 0; i < array_length(node->as.array.elements); i++) {
            const Type *type = node->type && node->type->kind == TYPE_ARRAY ? node->type->base :
                node->type && node->type->kind == TYPE_PACKED ? type_packed_element(node->type, i) : NULL;
            if (stored(loans, *(ASTNode **)array_get(node->as.array.elements, i), type)) loans->effects |= CONCURRENCY_PARAMETER_RETAIN;
        }
        if (stored(loans, node->as.array.repeat, node->type ? node->type->base : NULL)) loans->effects |= CONCURRENCY_PARAMETER_RETAIN;
        expression(loans, node->as.array.count_expr);
        return false;
    case AST_TABLE_LITERAL:
        for (size_t i = 0; i < array_length(node->as.table.fields); i++) {
            ASTNode *field = *(ASTNode **)array_get(node->as.table.fields, i);
            ASTNode *value = field->kind == AST_BIND ? field->as.bind.value :
                field->kind == AST_ASSIGN ? field->as.assign.value : field->as.member_assign.value;
            if (stored(loans, value, field_type(node, field))) loans->effects |= CONCURRENCY_PARAMETER_RETAIN;
        }
        return false;
    default: {
        size_t before = loans->reads;
        ast_for_each_child(node, loans, expression_child);
        /* Primitive arithmetic and String construction copy their inputs. */
        bool borrowed = (concurrency_transfer_requirements(node->type) & CONCURRENCY_TRANSFER_BORROWED) != 0;
        if (borrowed && loans->reads != before && !lender(loans, node)) loans->effects |= CONCURRENCY_PARAMETER_UNKNOWN;
        return borrowed && (lender(loans, node) || loans->reads != before);
    }
    }
}
static bool expression(Loans *loans, ASTNode *node) {
    bool related = expression_raw(loans, node);
    if (node && loans->strict &&
        (concurrency_transfer_requirements(node->type) & CONCURRENCY_TRANSFER_BORROWED) && !related)
        loans->effects |= CONCURRENCY_PARAMETER_UNKNOWN;
    return related;
}
static void statement(Loans *, ASTNode *);
static void statement_child(ASTNode *node, void *context) { statement(context, node); }
static void write(Loans *loans, ASTNode *target, const Type *storage, bool related) {
    if (lender(loans, target)) loans->effects |= concurrency_transfer_requirements(storage) ?
        CONCURRENCY_PARAMETER_WRITE_GRAPH : CONCURRENCY_PARAMETER_WRITE_INLINE;
    if (related) loans->effects |= CONCURRENCY_PARAMETER_RETAIN;
}
static void statement(Loans *loans, ASTNode *node) {
    if (!node || loans->failed) return;
    switch (node->kind) {
    case AST_PROGRAM: case AST_BLOCK:
    case AST_IF: case AST_WHILE: case AST_FOR: case AST_SWITCH: case AST_CASE:
        ast_for_each_child(node, loans, statement_child); return;
    case AST_BIND: case AST_ASSIGN: {
        ASTNode *value = node->kind == AST_BIND ? node->as.bind.value : node->as.assign.value;
        ASTNode *target = node->kind == AST_ASSIGN ? node->as.assign.target : NULL;
        bool direct = !target || (target->kind == AST_PATH && array_length(target->as.path.parts) == 1);
        const Type *storage = node->sym ? node->sym->type : target ? target->type : NULL;
        if (node->sema.reference_store && target && type_is_storage_reference(target->type)) storage = target->type->referent;
        bool related = stored(loans, value, storage);
        if (!direct || node->sema.reference_store) {
            expression(loans, target); write(loans, target, storage, related);
        } else if (node->sym && node->sym->is_global) {
            if (related) loans->effects |= CONCURRENCY_PARAMETER_RETAIN;
        } else if (related) add_alias(loans, node->sym);
        return;
    }
    case AST_MEMBER_ASSIGN: {
        expression(loans, node->as.member_assign.target);
        const Type *storage = node->sym ? node->sym->type : NULL;
        write(loans, node->as.member_assign.target, storage, stored(loans, node->as.member_assign.value, storage));
        return;
    }
    case AST_COMPOUND_ASSIGN: {
        ASTNode *target = node->as.compound.target;
        expression(loans, target); expression(loans, node->as.compound.value);
        const Type *storage = type_is_storage_reference(target->type) ? target->type->referent : target->type;
        write(loans, target, storage, false);
        return;
    }
    case AST_RETURN:
        if (stored(loans, node->as.ret.value, loans->function->type->ret)) loans->effects |= CONCURRENCY_PARAMETER_RETURN_ALIAS;
        return;
    case AST_TYPE_DEF: case AST_PACKED_DEF: case AST_ENUM_DEF:
        loans->effects |= CONCURRENCY_PARAMETER_UNKNOWN; return;
    case AST_TYPE_ALIAS: case AST_EXTERN_DEF: return;
    default: expression(loans, node); return;
    }
}
static uint32_t parameter_effects(Sema *sema, ASTNode *callable, size_t index, bool strict) {
    ASTNode *function = concurrency_callable_implementation(sema, callable);
    if (!function || index >= function->type->param_count || index >= array_length(function->as.func.params) ||
        sema->concurrency_parameter_depth >= 128) return CONCURRENCY_PARAMETER_UNKNOWN;
    if (function->sema.concurrency_parameter_epoch != sema->concurrency_epoch) {
        size_t count = function->type->param_count;
        if (count > SIZE_MAX / (2 * sizeof(uint32_t))) return CONCURRENCY_PARAMETER_UNKNOWN;
        uint32_t *effects = arena_alloc(sema->arena, 2 * count * sizeof *effects);
        if (!effects) return CONCURRENCY_PARAMETER_UNKNOWN;
        memset(effects, 0, 2 * count * sizeof *effects);
        function->sema.concurrency_parameters = effects;
        function->sema.concurrency_scoped_parameters = effects + count;
        function->sema.concurrency_parameter_epoch = sema->concurrency_epoch;
    }
    uint32_t *cached = &(strict ? function->sema.concurrency_scoped_parameters : function->sema.concurrency_parameters)[index];
    if (*cached & PARAMETER_COMPLETE) return *cached & ~(PARAMETER_COMPLETE | PARAMETER_CHECKING);
    if (*cached & PARAMETER_CHECKING) return CONCURRENCY_PARAMETER_UNKNOWN;
    *cached = PARAMETER_CHECKING;
    ASTNode *parameter = *(ASTNode **)array_get(function->as.func.params, index);
    if (!strict && !concurrency_transfer_requirements(parameter->type)) { *cached = PARAMETER_COMPLETE; return 0; }
    Loans loans = {.sema = sema, .function = function, .parameter = parameter->sym,
        .aliases = array_new(sizeof(ParameterAlias)), .strict = strict};
    if (!loans.aliases) loans.failed = true;
    if (type_param_moves(function->type, index)) loans.effects |= CONCURRENCY_PARAMETER_CONSUME;
    sema->concurrency_parameter_depth++;
    do {
        loans.changed = false;
        statement(&loans, function->as.func.body);
    } while (loans.changed && !loans.failed);
    sema->concurrency_parameter_depth--;
    array_destroy(loans.aliases);
    *cached = PARAMETER_COMPLETE | (loans.failed ? CONCURRENCY_PARAMETER_UNKNOWN : loans.effects);
    return *cached & ~PARAMETER_COMPLETE;
}
uint32_t concurrency_parameter_effects(Sema *sema, ASTNode *callable, size_t index) {
    return parameter_effects(sema, callable, index, false);
}
uint32_t concurrency_scoped_parameter_effects(Sema *sema, ASTNode *callable, size_t index) {
    return parameter_effects(sema, callable, index, true);
}
uint32_t concurrency_scoped_borrows(Sema *sema, ASTNode *callable) {
    ASTNode *function = concurrency_callable_implementation(sema, callable);
    if (!function || sema->concurrency_parameter_depth >= 128) return CONCURRENCY_PARAMETER_UNKNOWN;
    if (function->sema.concurrency_borrow_epoch != sema->concurrency_epoch) {
        function->sema.concurrency_borrow_epoch = sema->concurrency_epoch;
        function->sema.concurrency_borrow_group = 0;
    }
    uint32_t *cached = &function->sema.concurrency_borrow_group;
    if (*cached & PARAMETER_COMPLETE) return *cached & ~(PARAMETER_COMPLETE | PARAMETER_CHECKING);
    if (*cached & PARAMETER_CHECKING) return CONCURRENCY_PARAMETER_UNKNOWN;
    *cached = PARAMETER_CHECKING;
    Loans loans = {.sema = sema, .function = function, .aliases = array_new(sizeof(ParameterAlias)),
        .strict = true, .group = true};
    if (!loans.aliases) loans.failed = true;
    for (size_t i = 0; i < function->type->param_count; i++) {
        if (i >= array_length(function->as.func.params)) { loans.failed = true; break; }
        ASTNode *parameter = *(ASTNode **)array_get(function->as.func.params, i);
        uint32_t shape = concurrency_transfer_requirements(parameter->type);
        if (shape) {
            if (shape & ~(CONCURRENCY_TRANSFER_OWNED | CONCURRENCY_TRANSFER_BORROWED))
                loans.effects |= CONCURRENCY_PARAMETER_UNKNOWN;
            add_alias(&loans, parameter->sym);
            if (type_param_moves(function->type, i)) loans.effects |= CONCURRENCY_PARAMETER_CONSUME;
        }
    }
    sema->concurrency_parameter_depth++;
    do {
        loans.changed = false;
        statement(&loans, function->as.func.body);
    } while (loans.changed && !loans.failed);
    sema->concurrency_parameter_depth--;
    array_destroy(loans.aliases);
    *cached = PARAMETER_COMPLETE | (loans.failed ? CONCURRENCY_PARAMETER_UNKNOWN : loans.effects);
    return *cached & ~PARAMETER_COMPLETE;
}
bool concurrency_parameter_is_scoped(Sema *sema, ASTNode *callable, size_t index) {
    uint32_t effects = concurrency_parameter_effects(sema, callable, index);
    return !(effects & ~(CONCURRENCY_PARAMETER_READ | CONCURRENCY_PARAMETER_WRITE_INLINE));
}

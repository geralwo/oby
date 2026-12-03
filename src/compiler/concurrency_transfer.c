#include <string.h>
#include "compiler/concurrency.h"

enum { CAP_BORROW, CAP_OWNER, CAP_MOVED };
typedef struct { ASTNode *creation; bool proven, immortal, escaped, crossed; size_t region; } Root;
typedef struct { Symbol *symbol; size_t root; unsigned capability; size_t region; } TransferBinding;
typedef struct { ASTNode *node; const Type *storage_type; bool seen; } Handoff;
typedef struct { size_t environment, value; } CaptureEdge;
typedef struct {
    Sema *sema;
    Array *roots, *bindings, *handoffs, *captures;
    unsigned control_depth;
    size_t region, next_region;
    ASTNode *failure;
    const char *reason;
} Proof;

static void fail(Proof *proof, ASTNode *node, const char *reason) {
    if (!proof->reason) { proof->failure = node; proof->reason = reason; }
}
static bool push(Proof *proof, Array *array, const void *value) {
    if (array && array_push(array, value) == 0) return true;
    fail(proof, NULL, "out of memory proving transfer");
    return false;
}
static TransferBinding *binding(Proof *proof, Symbol *symbol) {
    for (size_t i = array_length(proof->bindings); i > 0; i--) {
        TransferBinding *entry = array_get(proof->bindings, i - 1);
        if (entry->symbol == symbol) return entry;
    }
    return NULL;
}
static Root *root(Proof *proof, size_t id) { return id ? array_get(proof->roots, id - 1) : NULL; }
static size_t new_root(Proof *proof, ASTNode *node, bool proven, bool immortal) {
    Root value = {.creation = node, .proven = proven, .immortal = immortal, .region = proof->region};
    return push(proof, proof->roots, &value) ? proof->roots->length : 0;
}
static bool word(Token token, const char *value) {
    return token.length == strlen(value) && !memcmp(token.start, value, token.length);
}
static bool moved(ASTNode *node) {
    return node && node->kind == AST_UNARY_EXPR && word(node->as.unary.op, "move");
}
static ASTNode *source(ASTNode *node) { return moved(node) ? node->as.unary.operand : node; }
static TransferBinding *direct_binding(Proof *proof, ASTNode *node) {
    node = source(node);
    return node && node->kind == AST_PATH && array_length(node->as.path.parts) == 1 ? binding(proof, node->sym) : NULL;
}
static size_t lender(Proof *proof, ASTNode *node) {
    if (!node) return 0;
    if (node->kind == AST_PATH) {
        TransferBinding *entry = binding(proof, node->sym);
        if (entry) return entry->root;
        for (size_t i = 0; i < array_length(node->sema.syms); i++) {
            entry = binding(proof, *(Symbol **)array_get(node->sema.syms, i));
            if (entry) return entry->root;
        }
    }
    if (node->kind == AST_MEMBER_ACCESS) return lender(proof, node->as.member_access.object);
    if (node->kind == AST_INDEX) return lender(proof, node->as.index.target);
    if (node->kind == AST_UNARY_EXPR) return lender(proof, node->as.unary.operand);
    return 0;
}
/* Fresh aggregates may copy inline locals/constants, but not call a helper or
   expose the partially constructed self through a default initializer. */
static bool inline_copy(ASTNode *node, unsigned depth) {
    if (!node || depth > 128 || concurrency_transfer_requirements(node->type)) return false;
    switch (node->kind) {
    case AST_NUMBER_LITERAL: case AST_CHAR_LITERAL: case AST_NULL: return true;
    case AST_PATH:
        return node->sym && (node->sym->has_const || (!node->sym->is_global && !node->sym->is_receiver && node->sym->kind != SYM_MEMBER));
    case AST_BINARY_EXPR: return inline_copy(node->as.binary.left, depth + 1) && inline_copy(node->as.binary.right, depth + 1);
    case AST_UNARY_EXPR: return !moved(node) && inline_copy(node->as.unary.operand, depth + 1);
    default: return false;
    }
}
static bool construction_expression(ASTNode *node, unsigned depth) {
    if (!node || depth > 128 || (concurrency_transfer_requirements(node->type) &
        (CONCURRENCY_TRANSFER_BORROWED | CONCURRENCY_TRANSFER_CALLABLE | CONCURRENCY_TRANSFER_UNKNOWN))) return false;
    switch (node->kind) {
    case AST_NUMBER_LITERAL: case AST_CHAR_LITERAL: case AST_STRING_LITERAL: case AST_NULL: return true;
    case AST_PATH:
        return node->sym && (node->sym->has_const || (!node->sym->is_global && !node->sym->is_receiver && node->sym->kind != SYM_MEMBER));
    case AST_BINARY_EXPR:
        return construction_expression(node->as.binary.left, depth + 1) && construction_expression(node->as.binary.right, depth + 1);
    case AST_UNARY_EXPR:
        return !moved(node) && construction_expression(node->as.unary.operand, depth + 1);
    case AST_INTERPOLATED_STRING:
        for (size_t i = 0; i < array_length(node->as.interpolated.parts); i++)
            if (!construction_expression(*(ASTNode **)array_get(node->as.interpolated.parts, i), depth + 1)) return false;
        return true;
    default: return false;
    }
}
static bool fresh_graph(ASTNode *node, unsigned depth) {
    if (!node || depth > 128 || node->sema.manual_alloc) return false;
    uint32_t shape = concurrency_transfer_requirements(node->type);
    if (!shape) return inline_copy(node, depth + 1);
    if (shape & (CONCURRENCY_TRANSFER_BORROWED | CONCURRENCY_TRANSFER_CALLABLE | CONCURRENCY_TRANSFER_UNKNOWN)) return false;
    if (node->kind == AST_STRING_LITERAL) return true;
    if (node->kind == AST_INTERPOLATED_STRING || (node->kind == AST_BINARY_EXPR && node->type->kind == TYPE_STRING))
        return construction_expression(node, depth + 1);
    if (node->kind == AST_ARRAY_LITERAL) {
        if (node->as.array.repeat) {
            if (!node->sema.count_const) return false;
            if (node->sema.count > 1 && type_owns_value(node->as.array.repeat->type) &&
                node->as.array.repeat->kind != AST_STRING_LITERAL) return false;
            return fresh_graph(node->as.array.repeat, depth + 1);
        }
        for (size_t i = 0; i < array_length(node->as.array.elements); i++)
            if (!fresh_graph(*(ASTNode **)array_get(node->as.array.elements, i), depth + 1)) return false;
        return true;
    }
    if (node->kind == AST_TABLE_LITERAL && node->type->kind == TYPE_OBJ) {
        for (Type *type = node->type; type; type = type->super_type) {
            if (array_length(type->initializers)) return false;
            if (type->members) for (size_t i = 0; i < array_length(type->members->symbols); i++) {
                Symbol *field = *(Symbol **)array_get(type->members->symbols, i);
                if (field->is_static || field->is_global || field->kind == SYM_TYPE) continue;
                ASTNode *value = ast_table_field_value(node, field);
                if (!value) value = field->init;
                if (!fresh_graph(value, depth + 1)) return false;
            }
        }
        return true;
    }
    return false;
}
static bool is_handoff(Proof *proof, ASTNode *node) {
    for (size_t i = 0; i < array_length(proof->handoffs); i++)
        if (((Handoff *)array_get(proof->handoffs, i))->node == node) return true;
    return false;
}
static void use(Proof *proof, ASTNode *node, size_t id) {
    if (id && root(proof, id)->crossed) fail(proof, node, "parent uses a value after its checked transfer");
}
static void escape(Proof *proof, size_t id) {
    if (id && root(proof, id)->crossed) fail(proof, root(proof, id)->creation, "parent retains a value after its checked transfer");
    if (id && !root(proof, id)->immortal) root(proof, id)->escaped = true;
}
static bool moved_capture(ASTNode *function, Symbol *symbol) {
    for (size_t i = 0; i < array_length(function->as.func.move_captures); i++)
        if ((*(ASTNode **)array_get(function->as.func.move_captures, i))->sym == symbol) return true;
    return false;
}
static size_t environment(Proof *proof, ASTNode *function) {
    bool constant = !array_length(function->sema.upvalues) && !array_length(function->as.func.move_captures);
    size_t id = new_root(proof, function, true, constant);
    if (!id) return 0;
    for (size_t i = 0; i < array_length(function->sema.upvalues); i++) {
        Symbol *symbol = *(Symbol **)array_get(function->sema.upvalues, i);
        uint32_t shape = concurrency_transfer_requirements(symbol->type);
        if (!shape) continue; /* captured inline bytes are independent copies */
        TransferBinding *entry = binding(proof, symbol);
        size_t child = entry ? entry->root : 0;
        use(proof, function, child);
        bool move = moved_capture(function, symbol);
        bool safe = child && !(shape & (CONCURRENCY_TRANSFER_BORROWED | CONCURRENCY_TRANSFER_CALLABLE | CONCURRENCY_TRANSFER_UNKNOWN)) &&
            (root(proof, child)->immortal || (move && entry->capability == CAP_OWNER && root(proof, child)->proven && !root(proof, child)->escaped));
        if (!safe) { root(proof, id)->proven = false; escape(proof, child); }
        if (child) { CaptureEdge edge = {id, child}; push(proof, proof->captures, &edge); }
        if (move && entry) entry->capability = CAP_MOVED;
    }
    for (size_t i = 0; i < array_length(function->as.func.move_captures); i++) {
        Symbol *symbol = (*(ASTNode **)array_get(function->as.func.move_captures, i))->sym;
        bool captured = false;
        for (size_t j = 0; j < array_length(function->sema.upvalues); j++)
            if (*(Symbol **)array_get(function->sema.upvalues, j) == symbol) captured = true;
        if (!captured) {
            root(proof, id)->proven = false;
            TransferBinding *entry = binding(proof, symbol);
            if (entry) { escape(proof, entry->root); entry->capability = CAP_MOVED; }
        }
    }
    return id;
}
static bool cross_graph(Proof *proof, ASTNode *node, size_t id, TransferBinding *owner, unsigned depth) {
    if (depth >= 128 || !id) { fail(proof, node, "capture graph requires a bounded ownership proof"); return false; }
    Root *value = root(proof, id);
    if (value->immortal) return true;
    if (value->crossed) { fail(proof, node, "value was already transferred"); return false; }
    if (!value->proven || value->escaped) {
        fail(proof, node, "owner has unproven construction, call, capture or container aliases"); return false;
    }
    for (size_t i = 0; i < proof->bindings->length; i++) {
        TransferBinding *alias = array_get(proof->bindings, i);
        if (alias != owner && alias->root == id && alias->capability != CAP_MOVED) {
            fail(proof, node, "owner has a live scoped alias or borrow at transfer"); return false;
        }
    }
    value->crossed = true;
    if (owner) owner->capability = CAP_MOVED;
    for (size_t i = 0; i < proof->captures->length; i++) {
        CaptureEdge edge = *(CaptureEdge *)array_get(proof->captures, i);
        if (edge.environment == id && !cross_graph(proof, node, edge.value, NULL, depth + 1)) return false;
    }
    return true;
}
static void handoff(Proof *proof, ASTNode *node, size_t id) {
    const Type *storage_type = NULL;
    for (size_t i = 0; i < proof->handoffs->length; i++) {
        Handoff *entry = array_get(proof->handoffs, i);
        if (entry->node == node) { entry->seen = true; storage_type = entry->storage_type; }
    }
    uint32_t shape = concurrency_transfer_requirements(storage_type);
    if (!shape) return; /* copies carry no aliases into the worker */
    shape |= concurrency_transfer_requirements(node->type);
    if (shape & CONCURRENCY_TRANSFER_BORROWED) { fail(proof, node, "borrowed references cannot cross this transfer boundary"); return; }
    /* A borrowed worker parameter still needs its concrete owner destroyed by
       the packet. Its ordinary non-owning conversion must not erase that type. */
    const Type *actual = source(node)->type;
    if (storage_type->kind == TYPE_OBJ && actual && actual->kind == TYPE_OBJ && actual != storage_type) {
        fail(proof, node, "transfer cannot erase its concrete destruction type"); return;
    }
    bool callable = storage_type->kind == TYPE_FUNC && node->type && node->type->kind == TYPE_FUNC;
    if ((shape & CONCURRENCY_TRANSFER_UNKNOWN) || ((shape & CONCURRENCY_TRANSFER_CALLABLE) && !callable)) {
        fail(proof, node, "value requires a concrete graph/callable transfer proof"); return;
    }
    Root *value = root(proof, id);
    if (callable) {
        ASTNode *function = value && value->creation->kind == AST_FUNC_LITERAL ? value->creation :
            concurrency_callable_implementation(proof->sema, node);
        if (!function || (concurrency_callable_body_effects(proof->sema, function) & ~CONCURRENCY_BLOCKING)) {
            fail(proof, node, "callable body has unverified concurrency effects"); return;
        }
        if (function->sema.concurrency_calls_native) {
            fail(proof, node, "callable needs reviewed native parameter lifetime contracts"); return;
        }
        uint32_t result_shape = concurrency_transfer_requirements(function->type->ret);
        if (result_shape & (CONCURRENCY_TRANSFER_BORROWED | CONCURRENCY_TRANSFER_UNKNOWN | CONCURRENCY_TRANSFER_CALLABLE)) {
            fail(proof, node, "callable result requires a scoped return/transfer proof"); return;
        }
        if (!value && !array_length(function->sema.upvalues)) return; /* immutable program code */
    }
    if (!value) { fail(proof, node, "transfer source is not a proven local owner"); return; }
    if (value->immortal) return; /* immutable program constants retain artifact lifetime */
    if (proof->control_depth && value->region != proof->region) {
        fail(proof, node, "control-flow transfer requires a path-sensitive proof"); return;
    }
    TransferBinding *owner = direct_binding(proof, node);
    if (proof->control_depth && owner && owner->region != proof->region) {
        fail(proof, node, "control-flow transfer requires a path-sensitive proof"); return;
    }
    if ((source(node)->kind == AST_PATH && !owner) ||
        (owner && (owner->capability != CAP_OWNER || owner->symbol->is_global))) {
        fail(proof, node, "transfer source is not an exclusively owned local binding"); return;
    }
    if (source(node)->kind == AST_MEMBER_ACCESS || source(node)->kind == AST_INDEX ||
        (source(node)->kind == AST_PATH && array_length(source(node)->as.path.parts) != 1)) {
        fail(proof, node, "projected ownership extraction requires a graph transfer proof"); return;
    }
    cross_graph(proof, node, id, owner, 0);
}

static size_t expression(Proof *, ASTNode *);
static size_t stored_root(Proof *proof, ASTNode *node, const Type *storage_type) {
    size_t id = expression(proof, node);
    uint32_t shape = concurrency_transfer_requirements(storage_type);
    if (!shape) return 0;
    if (!id && (!storage_type || (shape & CONCURRENCY_TRANSFER_BORROWED))) id = lender(proof, node);
    return id;
}
/* A direct opaque-resource method whose entire body forwards a trusted runtime
   primitive has a concrete ownership-result contract. Mutation, bound aliases,
   extra arguments/statements and ordinary similarly named factories do not. */
static bool runtime_owned_result(Proof *proof, ASTNode *call) {
    if (!call->sema.resource_entry && call->sema.builtin >= BUILTIN_SHARED_NEW && call->sema.builtin <= BUILTIN_SHARED_WITH_LOCKS)
        return true; /* the public boundary is checked before this region proof */
    if (!call->sema.resource_entry && (call->sema.builtin == BUILTIN_CHANNEL_SEND || call->sema.builtin == BUILTIN_CHANNEL_TRY_SEND)) return true;
    ASTNode *callee = call->as.call.callee;
    Symbol *target = callee->sym;
    if (!target || !(target->is_method || target->is_static) || target->concurrency_mutated || target->address_taken ||
        (!type_is_thread_resource(target->declaring_type) && !type_is_atomic(target->declaring_type) &&
         !type_is_cancellation(target->declaring_type) && !type_is_channel(target->declaring_type) && !type_is_channel_result(target->declaring_type)) ||
        ((!type_is_channel(target->declaring_type) && !type_is_channel_result(target->declaring_type)) &&
            (array_length(call->as.call.args) > 1 || (!type_is_cancellation(target->declaring_type) && array_length(call->as.call.args) != 1)))) return false;
    ASTNode *function = target->init;
    if (!function || function->kind != AST_FUNC_LITERAL || !function->sema.concurrency_checked ||
        function->sema.concurrency_epoch != proof->sema->concurrency_epoch) return false;
    ASTNode *body = function->as.func.body;
    if (!body || body->kind != AST_BLOCK || array_length(body->as.block.stmts) != 1) return false;
    ASTNode *statement = *(ASTNode **)array_get(body->as.block.stmts, 0);
    ASTNode *value = statement->kind == AST_RETURN ? statement->as.ret.value : NULL;
    if (!value || value->kind != AST_CALL) return false;
    return value->sema.builtin == BUILTIN_THREAD_JOIN || value->sema.builtin == BUILTIN_THREAD_OUTCOME_VALUE ||
        value->sema.builtin == BUILTIN_THREAD_OUTCOME_ERROR || value->sema.builtin == BUILTIN_THREAD_OUTCOME_TRACE ||
        value->sema.builtin == BUILTIN_ATOMIC_NEW || value->sema.builtin == BUILTIN_ATOMIC_CLONE ||
        value->sema.builtin == BUILTIN_CANCELLATION_SOURCE || value->sema.builtin == BUILTIN_CANCELLATION_CLONE ||
        value->sema.builtin == BUILTIN_CANCELLATION_TOKEN || value->sema.builtin == BUILTIN_CHANNEL_NEW ||
        value->sema.builtin == BUILTIN_CHANNEL_CLONE || value->sema.builtin == BUILTIN_CHANNEL_RECEIVE ||
        value->sema.builtin == BUILTIN_CHANNEL_TRY_RECEIVE || value->sema.builtin == BUILTIN_CHANNEL_VALUE ||
        value->sema.builtin == BUILTIN_CHANNEL_UNSENT;
}
static void expression_child(ASTNode *node, void *context) {
    Proof *proof = context;
    size_t id = expression(proof, node);
    use(proof, node, id);
}
static size_t expression(Proof *proof, ASTNode *node) {
    if (!node || proof->reason) return 0;
    bool boundary = is_handoff(proof, node);
    size_t result = 0;
    switch (node->kind) {
    case AST_PATH: case AST_MEMBER_ACCESS: case AST_INDEX:
        ast_for_each_child(node, proof, expression_child);
        result = lender(proof, node);
        use(proof, node, result);
        if (!concurrency_transfer_requirements(node->type)) result = 0;
        break;
    case AST_UNARY_EXPR:
        result = expression(proof, node->as.unary.operand);
        if (moved(node)) {
            TransferBinding *entry = direct_binding(proof, node);
            if (!boundary && entry) entry->capability = CAP_MOVED;
            if (!entry) { escape(proof, result); result = new_root(proof, node, false, false); }
        } else if (concurrency_transfer_requirements(node->type) & CONCURRENCY_TRANSFER_BORROWED)
            result = lender(proof, node->as.unary.operand);
        else result = 0;
        break;
    case AST_FUNC_LITERAL:
        result = environment(proof, node);
        break;
    case AST_CONDITIONAL_EXPR:
        for (size_t i = 0; i < proof->roots->length; i++) ((Root *)array_get(proof->roots, i))->proven = false;
        proof->control_depth++;
        ast_for_each_child(node, proof, expression_child);
        proof->control_depth--;
        if (type_owns_value(node->type)) result = new_root(proof, node, false, false);
        break;
    case AST_CALL: {
        size_t receiver = ast_call_shares_receiver(node) ? 0 : expression(proof, node->as.call.callee);
        ASTNode *target = concurrency_callable_implementation(proof->sema, node->as.call.callee);
        if (node->sema.builtin == BUILTIN_NONE && (!target || array_length(target->sema.upvalues))) escape(proof, receiver);
        bool array_operation = node->sema.builtin >= BUILTIN_ARRAY_PUSH && node->sema.builtin <= BUILTIN_ARRAY_SWAP;
        Type *receiver_type = node->as.call.callee->type;
        if (array_operation && (!receiver_type || receiver_type->kind != TYPE_ARRAY || concurrency_transfer_requirements(receiver_type->base)))
            escape(proof, receiver);
        for (size_t i = 0; i < array_length(node->as.call.args); i++) {
            ASTNode *argument = *(ASTNode **)array_get(node->as.call.args, i);
            const Type *storage = concurrency_argument_storage(proof->sema, node, i);
            size_t argument_root = stored_root(proof, argument, storage);
            if (is_handoff(proof, argument)) continue;
            if (node->sema.builtin == BUILTIN_REFERENCE) { result = lender(proof, argument); continue; }
            bool shared_borrow = !node->sema.resource_entry &&
                (node->sema.builtin == BUILTIN_SHARED_CLONE || node->sema.builtin == BUILTIN_SHARED_WITH_LOCK ||
                 node->sema.builtin == BUILTIN_SHARED_WITH_LOCKS);
            bool scoped = shared_borrow || (argument_root && target && concurrency_parameter_is_scoped(proof->sema, node->as.call.callee, i));
            if (!scoped) escape(proof, argument_root);
            if (argument_root && argument->sema.transfers) {
                TransferBinding *entry = direct_binding(proof, argument);
                if (entry) entry->capability = CAP_MOVED;
            }
        }
        if (type_owns_value(node->type)) result = new_root(proof, node, runtime_owned_result(proof, node), false);
        break;
    }
    case AST_ARRAY_LITERAL:
        for (size_t i = 0; i < array_length(node->as.array.elements); i++) {
            const Type *storage = node->type && node->type->kind == TYPE_ARRAY ? node->type->base :
                node->type && node->type->kind == TYPE_PACKED ? type_packed_element(node->type, i) : NULL;
            escape(proof, stored_root(proof, *(ASTNode **)array_get(node->as.array.elements, i), storage));
        }
        escape(proof, stored_root(proof, node->as.array.repeat, node->type ? node->type->base : NULL));
        expression(proof, node->as.array.count_expr);
        result = new_root(proof, node, fresh_graph(node, 0), false);
        break;
    case AST_TABLE_LITERAL:
        if (node->as.table.fields) for (size_t i = 0; i < node->as.table.fields->length; i++) {
            ASTNode *field = *(ASTNode **)array_get(node->as.table.fields, i);
            ASTNode *value = field->kind == AST_BIND ? field->as.bind.value :
                field->kind == AST_ASSIGN ? field->as.assign.value : field->as.member_assign.value;
            const char *name = field->kind == AST_BIND ? field->as.bind.name :
                field->kind == AST_MEMBER_ASSIGN ? field->as.member_assign.member : NULL;
            if (!name && field->kind == AST_ASSIGN && field->as.assign.target->kind == AST_PATH) {
                Array *parts = field->as.assign.target->as.path.parts;
                if (array_length(parts)) name = ((PathSegment *)array_get(parts, parts->length - 1))->name;
            }
            Symbol *member = name && node->type && node->type->members ? scope_lookup_local(node->type->members, name) : NULL;
            escape(proof, stored_root(proof, value, member ? member->type : NULL));
        }
        result = new_root(proof, node, fresh_graph(node, 0), false);
        break;
    default:
        ast_for_each_child(node, proof, expression_child);
        if (type_owns_value(node->type)) result = new_root(proof, node, fresh_graph(node, 0), node->kind == AST_STRING_LITERAL);
        break;
    }
    if (!result && (concurrency_transfer_requirements(node->type) & CONCURRENCY_TRANSFER_BORROWED))
        for (size_t i = 0; i < proof->roots->length; i++) ((Root *)array_get(proof->roots, i))->proven = false;
    if (boundary && !proof->reason) handoff(proof, node, result);
    return result;
}
static void statement(Proof *, ASTNode *);
static void control_child(ASTNode *node, void *context) {
    Proof *proof = context;
    if (!node || proof->reason) return;
    if (proof->next_region == SIZE_MAX) { fail(proof, node, "control region limit exceeded"); return; }
    size_t previous = proof->region, roots = proof->roots->length;
    proof->region = ++proof->next_region;
    statement(proof, node);
    /* A fresh local may move within this branch/iteration, but no fact from
       it may approve a sibling branch, loop backedge or outer continuation. */
    for (size_t i = roots; i < proof->roots->length; i++) ((Root *)array_get(proof->roots, i))->proven = false;
    proof->region = previous;
}
static void statement(Proof *proof, ASTNode *node) {
    if (!node || proof->reason) return;
    if (node->kind == AST_BLOCK || node->kind == AST_PROGRAM) {
        size_t base = proof->bindings->length;
        Array *statements = node->kind == AST_BLOCK ? node->as.block.stmts : node->as.program.stmts;
        for (size_t i = 0; i < array_length(statements); i++) statement(proof, *(ASTNode **)array_get(statements, i));
        array_set_length(proof->bindings, base);
        return;
    }
    if (node->kind == AST_BIND || node->kind == AST_ASSIGN) {
        ASTNode *value = node->kind == AST_BIND ? node->as.bind.value : node->as.assign.value;
        ASTNode *target = node->kind == AST_ASSIGN ? node->as.assign.target : NULL;
        bool declaration = node->kind == AST_BIND || node->as.assign.is_declaration;
        bool direct = !target || (target->kind == AST_PATH && array_length(target->as.path.parts) == 1);
        if (node->kind == AST_ASSIGN && node->sema.reference_store) {
            expression(proof, target);
            const Type *storage = target->type && type_is_storage_reference(target->type) ? target->type->referent : target->type;
            size_t id = stored_root(proof, value, storage);
            escape(proof, id);
            size_t container = lender(proof, target);
            if (container && concurrency_transfer_requirements(value->type)) root(proof, container)->proven = false;
            return; /* assignment through a reference does not retire its loan */
        }
        if (!direct) expression(proof, target);
        size_t id = direct ? expression(proof, value) : stored_root(proof, value, target->type);
        if (!direct) {
            escape(proof, id);
            size_t container = lender(proof, target);
            if (container && concurrency_transfer_requirements(value->type)) root(proof, container)->proven = false;
            return;
        }
        if (!node->sym) return;
        use(proof, value, id);
        uint32_t shape = concurrency_transfer_requirements(node->sym->type);
        if (!id && (shape & CONCURRENCY_TRANSFER_BORROWED)) id = lender(proof, value);
        TransferBinding *previous = direct_binding(proof, value);
        bool owns = type_owns_value(node->sym->type) &&
            (value->sema.produces_owner || (previous && (moved(value) || value->sema.transfers))) &&
            !(shape & CONCURRENCY_TRANSFER_BORROWED);
        if (previous && value->sema.transfers) previous->capability = CAP_MOVED;
        if (node->sym->is_global) escape(proof, id);
        TransferBinding *entry = declaration ? NULL : binding(proof, node->sym);
        TransferBinding fresh = {node->sym, id, owns ? CAP_OWNER : CAP_BORROW, entry ? entry->region : proof->region};
        if (entry) *entry = fresh;
        else push(proof, proof->bindings, &fresh);
        return;
    }
    if (node->kind == AST_MEMBER_ASSIGN) {
        expression(proof, node->as.member_assign.target);
        size_t id = stored_root(proof, node->as.member_assign.value, node->sym ? node->sym->type : NULL);
        escape(proof, id);
        size_t container = lender(proof, node->as.member_assign.target);
        if (container && concurrency_transfer_requirements(node->as.member_assign.value->type)) root(proof, container)->proven = false;
        return;
    }
    if (node->kind == AST_IF && node->as.if_stmt.cond->kind == AST_NUMBER_LITERAL &&
        (!strcmp(node->as.if_stmt.cond->as.literal.value, "0") || !strcmp(node->as.if_stmt.cond->as.literal.value, "1"))) {
        expression(proof, node->as.if_stmt.cond);
        statement(proof, !strcmp(node->as.if_stmt.cond->as.literal.value, "1") ?
            node->as.if_stmt.then_branch : node->as.if_stmt.else_branch);
        return;
    }
    if (node->kind == AST_IF || node->kind == AST_WHILE || node->kind == AST_FOR ||
        node->kind == AST_SWITCH || node->kind == AST_CONDITIONAL_EXPR) {
        for (size_t i = 0; i < proof->roots->length; i++) ((Root *)array_get(proof->roots, i))->proven = false;
        proof->control_depth++;
        ast_for_each_child(node, proof, control_child);
        proof->control_depth--;
        return;
    }
    if (node->kind == AST_RETURN) {
        size_t id = expression(proof, node->as.ret.value);
        if (!is_handoff(proof, node->as.ret.value)) escape(proof, id);
        return;
    }
    if (node->kind == AST_TYPE_DEF || node->kind == AST_PACKED_DEF || node->kind == AST_ENUM_DEF) {
        for (size_t i = 0; i < proof->roots->length; i++) {
            Root *value = array_get(proof->roots, i);
            if (value->crossed) fail(proof, node, "runtime declaration after transfer requires an effect proof");
            value->proven = false;
        }
        return;
    }
    if (node->kind == AST_TYPE_ALIAS || node->kind == AST_EXTERN_DEF) return;
    if (node->kind == AST_COMPOUND_ASSIGN) {
        expression(proof, node->as.compound.target); expression(proof, node->as.compound.value);
        if (type_owns_value(node->as.compound.target->type)) {
            TransferBinding *entry = direct_binding(proof, node->as.compound.target);
            if (entry) {
                entry->root = new_root(proof, node, false, false);
                entry->capability = CAP_OWNER;
            } else {
                size_t id = lender(proof, node->as.compound.target);
                if (id) root(proof, id)->proven = false;
            }
        }
        return;
    }
    expression(proof, node);
}

bool concurrency_require_transfers(Sema *sema, ASTNode *region, const ConcurrencyTransfer *values, size_t count) {
    Proof proof = {.sema = sema, .roots = array_new(sizeof(Root)), .bindings = array_new(sizeof(TransferBinding)),
        .handoffs = array_new(sizeof(Handoff)), .captures = array_new(sizeof(CaptureEdge))};
    if (!sema->concurrency_valid || !region || (count && !values)) fail(&proof, region, "transfer needs a checked concrete region");
    if (!proof.roots || !proof.bindings || !proof.handoffs || !proof.captures) fail(&proof, region, "out of memory proving transfer");
    for (size_t i = 0; i < count && !proof.reason; i++) {
        for (size_t j = 0; j < i; j++) if (values[i].value == values[j].value) fail(&proof, values[i].value, "duplicate transfer expression");
        if (!values[i].value || !values[i].storage_type) { fail(&proof, region, "missing transfer expression or storage type"); break; }
        Handoff value = {values[i].value, values[i].storage_type, false};
        push(&proof, proof.handoffs, &value);
    }
    if (!proof.reason && region->kind == AST_FUNC_LITERAL) {
        if (!region->sema.concurrency_checked || region->sema.concurrency_epoch != sema->concurrency_epoch)
            fail(&proof, region, "transfer needs a checked concrete region");
        for (size_t i = 0; i < array_length(region->as.func.params) && !proof.reason; i++) {
            ASTNode *parameter = *(ASTNode **)array_get(region->as.func.params, i);
            size_t id = concurrency_transfer_requirements(parameter->type) ? new_root(&proof, parameter, false, false) : 0;
            TransferBinding entry = {parameter->sym, id, type_param_moves(region->type, i) ? CAP_OWNER : CAP_BORROW, 0};
            push(&proof, proof.bindings, &entry);
        }
        statement(&proof, region->as.func.body);
    } else if (!proof.reason && region->kind == AST_PROGRAM) statement(&proof, region);
    else if (!proof.reason) fail(&proof, region, "transfer region must be a concrete function or program");
    for (size_t i = 0; i < array_length(proof.handoffs) && !proof.reason; i++)
        if (!((Handoff *)array_get(proof.handoffs, i))->seen) fail(&proof, region, "transfer expression is outside the checked region");
    array_destroy(proof.roots); array_destroy(proof.bindings); array_destroy(proof.handoffs); array_destroy(proof.captures);
    if (!proof.reason) return true;
    const char *old_file = sema->diag->file, *old_source = sema->diag->source;
    for (size_t i = 0; i < array_length(sema->programs); i++) {
        ProgramUnit *unit = *(ProgramUnit **)array_get(sema->programs, i);
        uintptr_t at = proof.failure ? (uintptr_t)proof.failure->token.start : 0, start = (uintptr_t)unit->source;
        if (unit->source && at >= start && at < start + strlen(unit->source)) diag_set_source(sema->diag, unit->file, unit->source);
    }
    diag_error(sema->diag, proof.failure ? proof.failure->token : (Token){0}, "%s", proof.reason);
    diag_set_source(sema->diag, old_file, old_source);
    sema->had_error = true;
    return false;
}

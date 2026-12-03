#include <string.h>
#include "compiler/concurrency.h"

typedef struct { ASTNode *caller, *target, *site; } CallEdge;
typedef struct {
    Sema *sema;
    Array *seen, *functions, *edges;
    const ConcurrencyNativeContract *contracts;
    size_t contract_count;
    ASTNode *function;
    bool failed;
} Analysis;

static void push(Analysis *analysis, Array *array, const void *value) {
    if (!array || array_push(array, value) != 0) analysis->failed = true;
}
static bool concrete_function(ASTNode *node) {
    return node && node->kind == AST_FUNC_LITERAL && node->type && node->type->kind == TYPE_FUNC &&
        (!node->as.func.type_params || node->sema.type_args);
}
static void mark_target(ASTNode *node) {
    if (!node) return;
    if (node->sym) node->sym->concurrency_mutated = true;
    if (node->kind == AST_PATH) for (size_t i = 0; i < array_length(node->sema.syms); i++) {
        Symbol *symbol = *(Symbol **)array_get(node->sema.syms, i);
        if (symbol) symbol->concurrency_mutated = true;
    }
    if (node->kind == AST_MEMBER_ACCESS) mark_target(node->as.member_access.object);
    if (node->kind == AST_INDEX) mark_target(node->as.index.target);
}
static void collect(ASTNode *node, void *context) {
    Analysis *analysis = context;
    if (!node || node->sema.concurrency_epoch == analysis->sema->concurrency_epoch) return;
    node->sema.concurrency_epoch = analysis->sema->concurrency_epoch;
    push(analysis, analysis->seen, &node);
    if (analysis->failed) return;
    if (node->kind == AST_FUNC_LITERAL) {
        node->sema.concurrency_checked = false;
        node->sema.concurrency_effects = 0;
        node->sema.concurrency_body_effects = node->sema.concurrency_capture_effects = 0;
        node->sema.concurrency_calls_native = false;
        node->sema.concurrency_origin = NULL;
        node->sema.concurrency_origin_effects = 0;
        if (concrete_function(node)) push(analysis, analysis->functions, &node);
        else {
            for (size_t i = 0; i < array_length(node->sema.insts); i++)
                collect(*(ASTNode **)array_get(node->sema.insts, i), analysis);
            return;
        }
    }
    ast_for_each_child(node, analysis, collect);
    for (size_t i = 0; i < array_length(node->sema.insts); i++)
        collect(*(ASTNode **)array_get(node->sema.insts, i), analysis);
}

/* An alias is a proof only while its binding and every link remain stable.
   Method dispatch/conditional factories/function parameters remain unknown. */
static ASTNode *initializer(Symbol *symbol) {
    if (!symbol) return NULL;
    if (symbol->init) return symbol->init;
    ASTNode *declaration = symbol->decl;
    if (!declaration) return NULL;
    if (declaration->kind == AST_ASSIGN && declaration->as.assign.is_declaration) return declaration->as.assign.value;
    if (declaration->kind == AST_BIND) return declaration->as.bind.value;
    return declaration->kind == AST_FUNC_LITERAL ? declaration : NULL;
}
static ASTNode *implementation(ASTNode *node, unsigned depth) {
    if (!node || depth > 64) return NULL;
    if (concrete_function(node)) return node;
    if (node->kind != AST_PATH && node->kind != AST_MEMBER_ACCESS) return NULL;
    if (node->sema.bound_method) return NULL;
    Symbol *symbol = node->sym;
    if (!symbol || symbol->native_id >= 0 || symbol->concurrency_mutated || symbol->address_taken ||
        (symbol->is_method && !symbol->is_global && !type_is_runtime_resource(symbol->declaring_type)) || symbol->virtual_slot) return NULL;
    return implementation(initializer(symbol), depth + 1);
}
static bool stable_callable(Symbol *symbol) {
    if (!symbol || symbol->concurrency_mutated || symbol->address_taken) return false;
    return symbol->native_id >= 0 || implementation(initializer(symbol), 0) != NULL;
}
static void effect(Analysis *analysis, uint32_t flags, ASTNode *origin) {
    if (!flags) return;
    analysis->function->sema.concurrency_effects |= flags;
    if (!analysis->function->sema.concurrency_origin) {
        analysis->function->sema.concurrency_origin = origin;
        analysis->function->sema.concurrency_origin_effects = flags;
    }
}
static uint32_t native_effects(Analysis *analysis, Symbol *symbol) {
    const NativeDecl *declaration = native_catalog_at(&analysis->sema->natives, symbol->native_id);
    if (!declaration) return CONCURRENCY_NATIVE_UNREVIEWED;
    for (size_t i = 0; i < analysis->contract_count; i++) {
        const ConcurrencyNativeContract *contract = &analysis->contracts[i];
        const NativeDecl *reviewed = &contract->declaration;
        if (!(contract->effects & ~CONCURRENCY_ALL_EFFECTS) &&
            reviewed->name && !strcmp(declaration->name, reviewed->name) &&
            ((!declaration->signature && !reviewed->signature) || (declaration->signature && reviewed->signature &&
             !strcmp(declaration->signature, reviewed->signature))) &&
            declaration->borrows_arguments == reviewed->borrows_arguments &&
            declaration->returns_owned == reviewed->returns_owned && declaration->abi_hash == reviewed->abi_hash)
            return contract->effects;
    }
    return CONCURRENCY_NATIVE_UNREVIEWED;
}
static void global_access(Analysis *analysis, ASTNode *node, bool write) {
    if (!node) return;
    if (node->kind == AST_PATH) {
        size_t count = array_length(node->sema.syms);
        for (size_t i = 0; i < (count ? count : 1); i++) {
            Symbol *symbol = count ? *(Symbol **)array_get(node->sema.syms, i) : node->sym;
            if (symbol && symbol->is_global && symbol->kind != SYM_TYPE && !symbol->has_const &&
                (write || !stable_callable(symbol)))
                effect(analysis, write ? CONCURRENCY_GLOBAL_WRITE : CONCURRENCY_GLOBAL_READ, node);
        }
    } else if (node->kind == AST_MEMBER_ACCESS) {
        global_access(analysis, node->as.member_access.object, write);
        Symbol *symbol = node->sym;
        if (symbol && symbol->is_global && !symbol->has_const && (write || !stable_callable(symbol)))
            effect(analysis, write ? CONCURRENCY_GLOBAL_WRITE : CONCURRENCY_GLOBAL_READ, node);
    } else if (node->kind == AST_INDEX) global_access(analysis, node->as.index.target, write);
}
static void call(Analysis *analysis, ASTNode *callee, ASTNode *site) {
    Symbol *symbol = callee ? callee->sym : NULL;
    if (symbol && symbol->native_id >= 0) {
        analysis->function->sema.concurrency_calls_native = true;
        effect(analysis, native_effects(analysis, symbol), site);
        return;
    }
    ASTNode *target = implementation(callee, 0);
    if (!target) { effect(analysis, CONCURRENCY_INDIRECT_CALL, site); return; }
    if (target->sema.concurrency_epoch != analysis->sema->concurrency_epoch) {
        effect(analysis, CONCURRENCY_UNKNOWN, site); return;
    }
    CallEdge edge = {analysis->function, target, site};
    push(analysis, analysis->edges, &edge);
}
static void scan(ASTNode *node, void *context) {
    Analysis *analysis = context;
    if (!node || analysis->failed) return;
    if (node->kind == AST_FUNC_LITERAL) return; /* construction does not execute its body */
    if (node->kind == AST_EXTERN_DEF || node->kind == AST_TYPE_ALIAS) return;
    if (node->kind == AST_TYPE_DEF || node->kind == AST_PACKED_DEF || node->kind == AST_ENUM_DEF) {
        effect(analysis, CONCURRENCY_UNKNOWN, node); return;
    }
    if (node->kind == AST_BIND) { scan(node->as.bind.value, analysis); return; }
    if (node->type && (node->type->referent || node->type->kind == TYPE_REFERENCE))
        effect(analysis, CONCURRENCY_REFERENCE_MEMORY, node);
    global_access(analysis, node, false);
    if (node->kind == AST_ASSIGN && !node->as.assign.is_declaration)
        global_access(analysis, node->as.assign.target, true);
    if (node->kind == AST_COMPOUND_ASSIGN) global_access(analysis, node->as.compound.target, true);
    if (node->kind == AST_MEMBER_ASSIGN) {
        global_access(analysis, node->as.member_assign.target, true);
        if (node->sym && node->sym->is_global) effect(analysis, CONCURRENCY_GLOBAL_WRITE, node);
    }
    /* Constructor/default-field/virtual-method effects need their own typed
       proof. Until that is available, object construction must not look pure. */
    if (node->kind == AST_TABLE_LITERAL) effect(analysis, CONCURRENCY_UNKNOWN, node);
    if (node->kind == AST_CASE && node->sym) effect(analysis, CONCURRENCY_INDIRECT_CALL, node);
    if (node->kind == AST_CALL) {
        ASTNode *callee = node->as.call.callee;
        bool channel_operation = node->sema.builtin >= BUILTIN_CHANNEL_SEND && node->sema.builtin <= BUILTIN_CHANNEL_TRY_RECEIVE;
        bool reviewed_resource = (node->sema.builtin >= BUILTIN_ATOMIC_NEW && node->sema.builtin <= BUILTIN_CHANNEL_CLOSE) ||
            (node->sema.builtin >= BUILTIN_CHANNEL_RECEIVE && node->sema.builtin <= BUILTIN_CHANNEL_UNSENT);
        if ((node->sema.resource_entry && !reviewed_resource) ||
            (node->sema.builtin >= BUILTIN_THREAD_SPAWN && node->sema.builtin <= BUILTIN_THREAD_OUTCOME_VALUE))
            effect(analysis, CONCURRENCY_UNKNOWN, node);
        else if (node->sema.builtin == BUILTIN_SHARED_WITH_LOCK || node->sema.builtin == BUILTIN_SHARED_WITH_LOCKS || channel_operation)
            effect(analysis, CONCURRENCY_BLOCKING, node);
        else if (node->sema.builtin == BUILTIN_REFERENCE || node->sema.builtin == BUILTIN_FREE ||
            node->sema.builtin == BUILTIN_MALLOC_STRING) effect(analysis, CONCURRENCY_REFERENCE_MEMORY, node);
        else if (node->sema.builtin == BUILTIN_NONE &&
                 !(callee && callee->type && (callee->type->kind == TYPE_PACKED || callee->type->kind == TYPE_ENUM)))
            call(analysis, callee, node);
    }
    ast_for_each_child(node, analysis, scan);
}
static bool moved_capture(ASTNode *function, Symbol *symbol) {
    for (size_t i = 0; i < array_length(function->as.func.move_captures); i++)
        if ((*(ASTNode **)array_get(function->as.func.move_captures, i))->sym == symbol) return true;
    return false;
}

bool concurrency_analyze(Sema *sema, const ConcurrencyNativeContract *contracts, size_t count) {
    sema->concurrency_valid = false;
    sema->concurrency_parameter_depth = 0;
    if (sema->concurrency_epoch == UINT64_MAX) {
        sema->had_error = true;
        diag_error(sema->diag, (Token){0}, "concurrency analysis generation exhausted");
        return false;
    }
    sema->concurrency_epoch++;
    Analysis analysis = {.sema = sema, .seen = array_new(sizeof(ASTNode *)),
        .functions = array_new(sizeof(ASTNode *)), .edges = array_new(sizeof(CallEdge)),
        .contracts = contracts, .contract_count = contracts ? count : 0};
    if (!analysis.seen || !analysis.functions || !analysis.edges) analysis.failed = true;
    for (size_t i = 0; i < array_length(sema->programs); i++)
        collect((*(ProgramUnit **)array_get(sema->programs, i))->program, &analysis);
    for (size_t i = 0; i < array_length(sema->types.all); i++) {
        Type *type = *(Type **)array_get(sema->types.all, i);
        if (!type->is_template) collect(type->inst_body, &analysis);
    }
    /* Compute writes only after discovery. A later declaration/path must never
       clear an earlier write, and rerunning analysis replaces all proof state. */
    for (size_t i = 0; i < array_length(analysis.seen); i++) {
        ASTNode *node = *(ASTNode **)array_get(analysis.seen, i);
        if (node->sym) node->sym->concurrency_mutated = false;
        if (node->kind == AST_PATH) for (size_t j = 0; j < array_length(node->sema.syms); j++) {
            Symbol *symbol = *(Symbol **)array_get(node->sema.syms, j);
            if (symbol) symbol->concurrency_mutated = false;
        }
    }
    for (size_t i = 0; i < array_length(analysis.seen); i++) {
        ASTNode *node = *(ASTNode **)array_get(analysis.seen, i);
        if (node->kind == AST_ASSIGN && !node->as.assign.is_declaration) mark_target(node->as.assign.target);
        if (node->kind == AST_COMPOUND_ASSIGN) mark_target(node->as.compound.target);
        if (node->kind == AST_MEMBER_ASSIGN && !node->as.member_assign.is_declaration) {
            mark_target(node->as.member_assign.target);
            if (node->sym) node->sym->concurrency_mutated = true;
        }
    }
    for (size_t i = 0; i < array_length(analysis.functions) && !analysis.failed; i++) {
        ASTNode *function = *(ASTNode **)array_get(analysis.functions, i);
        analysis.function = function;
        for (size_t j = 0; j < array_length(function->sema.upvalues); j++) {
            Symbol *symbol = *(Symbol **)array_get(function->sema.upvalues, j);
            uint32_t requirements = concurrency_transfer_requirements(symbol->type);
            if (requirements) effect(&analysis, moved_capture(function, symbol) ?
                CONCURRENCY_OWNERSHIP_REVIEW : CONCURRENCY_BORROWED_CAPTURE, function);
        }
        function->sema.concurrency_capture_effects = function->sema.concurrency_effects;
        function->sema.concurrency_effects = 0;
        scan(function->as.func.body, &analysis);
        function->sema.concurrency_body_effects = function->sema.concurrency_effects;
        function->sema.concurrency_effects |= function->sema.concurrency_capture_effects;
    }
    bool changed = true;
    while (changed && !analysis.failed) {
        changed = false;
        for (size_t i = 0; i < array_length(analysis.edges); i++) {
            CallEdge *edge = array_get(analysis.edges, i);
            uint32_t before = edge->caller->sema.concurrency_effects;
            bool before_native = edge->caller->sema.concurrency_calls_native;
            edge->caller->sema.concurrency_calls_native |= edge->target->sema.concurrency_calls_native;
            edge->caller->sema.concurrency_body_effects |= edge->target->sema.concurrency_effects;
            edge->caller->sema.concurrency_effects |= edge->target->sema.concurrency_effects;
            if (before != edge->caller->sema.concurrency_effects || before_native != edge->caller->sema.concurrency_calls_native) {
                changed = true;
                if (!edge->caller->sema.concurrency_origin) {
                    edge->caller->sema.concurrency_origin = edge->target->sema.concurrency_origin ?
                        edge->target->sema.concurrency_origin : edge->site;
                    edge->caller->sema.concurrency_origin_effects = edge->target->sema.concurrency_origin_effects;
                }
            }
        }
    }
    for (size_t i = 0; i < array_length(analysis.functions); i++) {
        ASTNode *function = *(ASTNode **)array_get(analysis.functions, i);
        function->sema.concurrency_checked = !analysis.failed;
        if (analysis.failed) function->sema.concurrency_effects = CONCURRENCY_UNKNOWN;
    }
    array_destroy(analysis.seen); array_destroy(analysis.functions); array_destroy(analysis.edges);
    if (analysis.failed) {
        sema->had_error = true;
        diag_error(sema->diag, (Token){0}, "out of memory analyzing concurrency effects");
    }
    sema->concurrency_valid = !analysis.failed;
    return !analysis.failed;
}

uint32_t concurrency_callable_effects(const Sema *sema, ASTNode *callable) {
    ASTNode *function = concurrency_callable_implementation(sema, callable);
    return function ? function->sema.concurrency_effects : CONCURRENCY_UNKNOWN;
}
ASTNode *concurrency_callable_implementation(const Sema *sema, ASTNode *callable) {
    if (!sema || !sema->concurrency_valid) return NULL;
    ASTNode *function = implementation(callable, 0);
    return function && function->sema.concurrency_checked && function->sema.concurrency_epoch == sema->concurrency_epoch ? function : NULL;
}
uint32_t concurrency_callable_body_effects(const Sema *sema, ASTNode *callable) {
    ASTNode *function = concurrency_callable_implementation(sema, callable);
    return function ? function->sema.concurrency_body_effects : CONCURRENCY_UNKNOWN;
}
bool concurrency_require_callable(Sema *sema, ASTNode *callable, uint32_t forbidden) {
    uint32_t blocked = concurrency_callable_effects(sema, callable) & forbidden;
    if (!blocked) return true;
    ASTNode *function = implementation(callable, 0);
    ASTNode *origin = function ? function->sema.concurrency_origin : NULL;
    if (function && (function->sema.concurrency_origin_effects & blocked))
        blocked &= function->sema.concurrency_origin_effects;
    else origin = NULL;
    const char *reason = blocked & (CONCURRENCY_GLOBAL_READ | CONCURRENCY_GLOBAL_WRITE) ? "mutable program globals" :
        blocked & CONCURRENCY_NATIVE_UNREVIEWED ? "a native call without a reviewed concurrency contract" :
        blocked & CONCURRENCY_INDIRECT_CALL ? "an unverified indirect or method call" :
        blocked & CONCURRENCY_BORROWED_CAPTURE ? "a borrowed callable capture" :
        blocked & CONCURRENCY_OWNERSHIP_REVIEW ? "an owned capture requiring alias/transfer proof" :
        blocked & CONCURRENCY_REFERENCE_MEMORY ? "reference memory requiring scoped-borrow proof" :
        blocked & CONCURRENCY_MAIN_THREAD ? "a main-thread-only native call" :
        blocked & CONCURRENCY_BLOCKING ? "a blocking synchronization operation" : "an unknown concurrency effect";
    const char *old_file = sema->diag->file, *old_source = sema->diag->source;
    const char *origin_file = NULL;
    for (size_t i = 0; i < array_length(sema->programs); i++) {
        ProgramUnit *unit = *(ProgramUnit **)array_get(sema->programs, i);
        if (!unit->source) continue;
        uintptr_t start = (uintptr_t)unit->source, end = start + strlen(unit->source);
        uintptr_t at = callable ? (uintptr_t)callable->token.start : 0;
        if (at >= start && at < end) diag_set_source(sema->diag, unit->file, unit->source);
        at = origin ? (uintptr_t)origin->token.start : 0;
        if (at >= start && at < end) origin_file = unit->file;
    }
    diag_error(sema->diag, callable ? callable->token : (Token){0}, "checked callable reaches %s", reason);
    if (origin && origin_file) diag_note(sema->diag, origin_file, origin->token.line, "capability introduced here");
    diag_set_source(sema->diag, old_file, old_source);
    sema->had_error = true;
    return false;
}

static uint32_t transfer(const Type *type, const Type **path, size_t depth) {
    if (type_is_shared(type) || type_is_atomic(type) || type_is_cancellation(type) || type_is_channel(type)) return CONCURRENCY_TRANSFER_OWNED;
    if (type_is_channel_result(type)) return CONCURRENCY_TRANSFER_UNKNOWN;
    if (type_is_thread_resource(type)) return CONCURRENCY_TRANSFER_UNKNOWN;
    if (!type || type->kind == TYPE_UNKNOWN || type->is_template || depth >= 128) return CONCURRENCY_TRANSFER_UNKNOWN;
    if (type->referent || type->kind == TYPE_REFERENCE) return CONCURRENCY_TRANSFER_BORROWED;
    for (size_t i = 0; i < depth; i++) if (path[i] == type) return 0;
    path[depth++] = type;
    switch (type->kind) {
    case TYPE_VOID: case TYPE_NULL: return CONCURRENCY_TRANSFER_INLINE;
    case TYPE_ENUM: return transfer(type->base, path, depth);
    case TYPE_STRING: return CONCURRENCY_TRANSFER_OWNED;
    case TYPE_FUNC: return CONCURRENCY_TRANSFER_CALLABLE;
    case TYPE_ARRAY: return CONCURRENCY_TRANSFER_OWNED | transfer(type->base, path, depth);
    case TYPE_PACKED: {
        uint32_t result = 0;
        if (type->packed_fields) for (size_t i = 0; i < array_length(type->packed_fields); i++)
            result |= transfer((*(Symbol **)array_get(type->packed_fields, i))->type, path, depth);
        else if (type->base) result |= transfer(type->base, path, depth);
        return result;
    }
    case TYPE_OBJ: {
        uint32_t result = CONCURRENCY_TRANSFER_OWNED;
        if (!type->definition && !type->generic_object) result |= CONCURRENCY_TRANSFER_UNKNOWN;
        if (type->super_type) result |= transfer(type->super_type, path, depth);
        if (type->members) for (size_t i = 0; i < array_length(type->members->symbols); i++) {
            Symbol *field = *(Symbol **)array_get(type->members->symbols, i);
            if (!field->is_static && !field->is_global && field->kind != SYM_TYPE)
                result |= transfer(field->type, path, depth);
        }
        return result;
    }
    default: return CONCURRENCY_TRANSFER_UNKNOWN;
    }
}
uint32_t concurrency_transfer_requirements(const Type *type) {
    const Type *path[128];
    return transfer(type, path, 0);
}

typedef struct { Sema *sema; Array *boundaries; bool failed; } ThreadProof;
static void thread_boundaries(ASTNode *node, void *context) {
    ThreadProof *proof = context;
    if (!node || node->kind == AST_FUNC_LITERAL) return;
    if (node->kind == AST_CALL && node->as.call.callee->sym && type_is_atomic(node->as.call.callee->sym->declaring_type) &&
        (node->as.call.callee->sym->concurrency_mutated || node->as.call.callee->sym->address_taken)) {
        diag_error(proof->sema->diag, node->token, "Atomic operations require a stable checked method");
        proof->sema->had_error = true;
    }
    if (node->kind == AST_CALL && node->as.call.callee->sym && type_is_cancellation(node->as.call.callee->sym->declaring_type) &&
        (node->as.call.callee->sym->concurrency_mutated || node->as.call.callee->sym->address_taken)) {
        diag_error(proof->sema->diag, node->token, "cancellation operations require a stable checked method");
        proof->sema->had_error = true;
    }
    if (node->kind == AST_CALL && node->as.call.callee->sym &&
        (type_is_channel(node->as.call.callee->sym->declaring_type) || type_is_channel_result(node->as.call.callee->sym->declaring_type)) &&
        (node->as.call.callee->sym->concurrency_mutated || node->as.call.callee->sym->address_taken)) {
        diag_error(proof->sema->diag, node->token, "Channel operations require a stable checked method");
        proof->sema->had_error = true;
    }
    if (node->kind == AST_CALL && !node->sema.resource_entry &&
        (node->sema.builtin == BUILTIN_CHANNEL_SEND || node->sema.builtin == BUILTIN_CHANNEL_TRY_SEND)) {
        ConcurrencyTransfer value = {*(ASTNode **)array_get(node->as.call.args, 1), node->as.call.callee->type->params[1]};
        if (array_push(proof->boundaries, &value) != 0) proof->failed = true;
    }
    if (node->kind == AST_CALL && node->sema.builtin == BUILTIN_THREAD_SPAWN) {
        for (size_t i = 0; i < array_length(node->as.call.args); i++) {
            ConcurrencyTransfer value = {*(ASTNode **)array_get(node->as.call.args, i), node->as.call.callee->type->params[i]};
            if (array_push(proof->boundaries, &value) != 0) proof->failed = true;
        }
    }
    if (node->kind == AST_CALL && !node->sema.resource_entry &&
        node->sema.builtin >= BUILTIN_SHARED_NEW && node->sema.builtin <= BUILTIN_SHARED_WITH_LOCKS) {
        Symbol *target = node->as.call.callee->sym;
        if (node->sema.builtin != BUILTIN_SHARED_WITH_LOCKS && (!target || target->concurrency_mutated || target->address_taken)) {
            diag_error(proof->sema->diag, node->token, "Shared operations require a stable checked method");
            proof->sema->had_error = true;
        }
        if (node->sema.builtin == BUILTIN_SHARED_NEW) {
            ConcurrencyTransfer value = {*(ASTNode **)array_get(node->as.call.args, 0), node->as.call.callee->type->params[0]};
            if (array_push(proof->boundaries, &value) != 0) proof->failed = true;
        } else if (node->sema.builtin == BUILTIN_SHARED_WITH_LOCK || node->sema.builtin == BUILTIN_SHARED_WITH_LOCKS) {
            ASTNode *callback = *(ASTNode **)array_get(node->as.call.args, array_length(node->as.call.args) - 1);
            uint32_t shape = concurrency_transfer_requirements(callback->type->ret);
            ASTNode *implementation = concurrency_callable_implementation(proof->sema, callback);
            bool consumes = false;
            for (size_t i = 0; i < callback->type->param_count; i++) consumes |= type_param_moves(callback->type, i);
            if (!implementation || consumes ||
                (concurrency_callable_effects(proof->sema, callback) & ~CONCURRENCY_REFERENCE_MEMORY) ||
                (concurrency_scoped_borrows(proof->sema, callback) &
                    ~(CONCURRENCY_PARAMETER_READ | CONCURRENCY_PARAMETER_WRITE_INLINE)) ||
                (shape != CONCURRENCY_TRANSFER_INLINE && shape != CONCURRENCY_TRANSFER_OWNED)) {
                diag_error(proof->sema->diag, callback->token,
                    "with_lock requires a verified scoped callback; protected aliases cannot escape and unrelated references are forbidden");
                proof->sema->had_error = true;
            }
        }
    }
    if (ast_call_shares_receiver(node)) {
        for (size_t i = 0; i < array_length(node->as.call.args); i++)
            thread_boundaries(*(ASTNode **)array_get(node->as.call.args, i), context);
    } else ast_for_each_child(node, context, thread_boundaries);
}
static void thread_regions(ASTNode *node, void *context) {
    Sema *sema = context;
    if (!node || node->sema.thread_epoch == sema->concurrency_epoch) return;
    node->sema.thread_epoch = sema->concurrency_epoch;
    bool definition_body = node->type && node->type->definition && node->type->definition->kind == AST_TYPE_DEF &&
        node == node->type->definition->as.type_def.body;
    if ((node->kind == AST_TABLE_LITERAL || node->sema.manual_alloc) && type_is_runtime_resource(node->type) &&
        node != node->type->inst_body && !definition_body) {
        diag_error(sema->diag, node->token, type_is_shared(node->type) ?
            "Shared handles can only be created by their checked constructor or clone" :
            type_is_atomic(node->type) ? "Atomic handles can only be created by their checked constructor or clone" :
            type_is_cancellation(node->type) ? "cancellation handles can only be created by their checked source/token factories" :
            type_is_channel(node->type) || type_is_channel_result(node->type) ? "Channel handles/results can only be created by checked Channel operations" :
            "Thread handles/outcomes can only be created by Thread::spawn or join_result"); sema->had_error = true;
    }
    if ((node->kind == AST_PATH || node->kind == AST_MEMBER_ACCESS) && node->sym &&
        type_is_shared(node->sym->declaring_type) && !strcmp(node->sym->name, "new") &&
        !node->sema.resource_call_target) {
        diag_error(sema->diag, node->token, "Shared ownership adoption requires a direct checked constructor call");
        sema->had_error = true;
    }
    if ((node->kind == AST_PATH || node->kind == AST_MEMBER_ACCESS) && node->sym &&
        type_is_channel(node->sym->declaring_type) &&
        (!strcmp(node->sym->name, "send") || !strcmp(node->sym->name, "try_send")) && !node->sema.resource_call_target &&
        !(node->sym->decl && node->sym->decl->kind == AST_ASSIGN && node->sym->decl->as.assign.is_declaration &&
            node->sym->decl->as.assign.target == node)) {
        diag_error(sema->diag, node->token, "Channel ownership transfer requires a direct checked send call");
        sema->had_error = true;
    }
    if (node->kind == AST_PROGRAM || (node->kind == AST_FUNC_LITERAL && node->sema.concurrency_checked)) {
        ThreadProof proof = {.sema = sema, .boundaries = array_new(sizeof(ConcurrencyTransfer))};
        if (!proof.boundaries) proof.failed = true;
        if (!proof.failed) thread_boundaries(node->kind == AST_FUNC_LITERAL ? node->as.func.body : node, &proof);
        if (proof.failed) { diag_error(sema->diag, node->token, "out of memory checking thread transfers"); sema->had_error = true; }
        else if (proof.boundaries->length) concurrency_require_transfers(sema, node, proof.boundaries->buffer, proof.boundaries->length);
        array_destroy(proof.boundaries);
    }
    ast_for_each_child(node, context, thread_regions);
    for (size_t i = 0; i < array_length(node->sema.insts); i++) thread_regions(*(ASTNode **)array_get(node->sema.insts, i), context);
}
bool concurrency_check_threads(Sema *sema) {
    for (size_t i = 0; i < array_length(sema->programs); i++) {
        ProgramUnit *unit = *(ProgramUnit **)array_get(sema->programs, i);
        diag_set_source(sema->diag, unit->file, unit->source);
        thread_regions(unit->program, sema);
    }
    for (size_t i = 0; i < array_length(sema->types.all); i++) {
        Type *type = *(Type **)array_get(sema->types.all, i);
        if (type_is_runtime_resource(type->super_type)) {
            diag_error(sema->diag, type->use_tok.length ? type->use_tok : type->decl_tok,
                type_is_shared(type->super_type) ? "cannot inherit the opaque Shared handle type" :
                type_is_atomic(type->super_type) ? "cannot inherit the opaque Atomic handle type" :
                type_is_cancellation(type->super_type) ? "cannot inherit an opaque cancellation type" :
                type_is_channel(type->super_type) || type_is_channel_result(type->super_type) ? "cannot inherit an opaque Channel type" :
                "cannot inherit the opaque Thread handle/outcome type"); sema->had_error = true;
        }
        if (!type->is_template) thread_regions(type->inst_body, sema);
    }
    return !sema->had_error;
}

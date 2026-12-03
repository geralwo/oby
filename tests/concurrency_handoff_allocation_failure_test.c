#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "compiler/frontend.h"
#include "compiler/concurrency.h"
#include "native/native.h"

void *__real_malloc(size_t size);
void *__real_calloc(size_t count, size_t size);
void *__real_realloc(void *pointer, size_t size);
static size_t refuse = SIZE_MAX, allocations;
static bool fails(void) { return refuse != SIZE_MAX && allocations++ == refuse; }
void *__wrap_malloc(size_t size) { return fails() ? NULL : __real_malloc(size); }
void *__wrap_calloc(size_t count, size_t size) { return fails() ? NULL : __real_calloc(count, size); }
void *__wrap_realloc(void *pointer, size_t size) { return fails() ? NULL : __real_realloc(pointer, size); }

int main(void) {
    Frontend frontend;
    frontend_init(&frontend); frontend.natives = native_catalog();
    diag_set_capture(&frontend.diag, true);
    assert(frontend_run(&frontend, "handoff-oom.oby", strdup(
        "inspect := (int[] data) -> int { return data.length }\n"
        "accept := (move int[] data) {}\n"
        "run := () { values := [1]; accept(move values) }\n")));
    ASTNode *region = scope_lookup(frontend.sema.global, "run")->decl->as.assign.value;
    ASTNode *call = *(ASTNode **)array_get(region->as.func.body->as.block.stmts, 1);
    assert(call->kind == AST_CALL);
    ConcurrencyTransfer value = {*(ASTNode **)array_get(call->as.call.args, 0), call->as.call.callee->type->params[0]};
    assert(concurrency_require_transfers(&frontend.sema, region, &value, 1));
    /* Four state-array headers followed by three first buffers. Each failed
       proof must reject, release partial state, and leave the AST reusable. */
    for (size_t i = 0; i < 7; i++) {
        allocations = 0; refuse = i;
        bool result = concurrency_require_transfers(&frontend.sema, region, &value, 1);
        refuse = SIZE_MAX;
        assert(!result && frontend.diag.entries && frontend.diag.entries->length);
        DiagEntry *entry = array_get(frontend.diag.entries, frontend.diag.entries->length - 1);
        assert(strstr(entry->message, "out of memory"));
        assert(concurrency_require_transfers(&frontend.sema, region, &value, 1));
    }
    ASTNode *helper = scope_lookup(frontend.sema.global, "inspect")->decl->as.assign.value;
    allocations = 0; refuse = 0;
    uint32_t effects = concurrency_parameter_effects(&frontend.sema, helper, 0);
    refuse = SIZE_MAX;
    assert(effects == CONCURRENCY_PARAMETER_UNKNOWN);
    assert(!concurrency_parameter_is_scoped(&frontend.sema, helper, 0));
    assert(concurrency_analyze(&frontend.sema, NULL, 0));
    assert(concurrency_parameter_is_scoped(&frontend.sema, helper, 0));
    assert(concurrency_analyze(&frontend.sema, NULL, 0));
    allocations = 0; refuse = 0;
    effects = concurrency_scoped_parameter_effects(&frontend.sema, helper, 0);
    refuse = SIZE_MAX;
    assert(effects == CONCURRENCY_PARAMETER_UNKNOWN);
    assert(concurrency_scoped_parameter_effects(&frontend.sema, helper, 0) == CONCURRENCY_PARAMETER_UNKNOWN);
    assert(concurrency_analyze(&frontend.sema, NULL, 0));
    assert(concurrency_scoped_parameter_effects(&frontend.sema, helper, 0) == CONCURRENCY_PARAMETER_READ);
    allocations = 0; refuse = 0;
    effects = concurrency_scoped_borrows(&frontend.sema, helper);
    refuse = SIZE_MAX;
    assert(effects == CONCURRENCY_PARAMETER_UNKNOWN);
    assert(concurrency_scoped_borrows(&frontend.sema, helper) == CONCURRENCY_PARAMETER_UNKNOWN);
    assert(concurrency_analyze(&frontend.sema, NULL, 0));
    assert(concurrency_scoped_borrows(&frontend.sema, helper) == CONCURRENCY_PARAMETER_READ);
    frontend_free(&frontend);
    frontend_init(&frontend); frontend.natives = native_catalog();
    diag_set_capture(&frontend.diag, true);
    assert(frontend_run(&frontend, "capture-oom.oby", strdup(
        "type Job = () -> int\naccept := (move Job worker) {}\n"
        "run := () { values := [1]; worker := () [move values] -> int { return values.length }; accept(move worker) }\n")));
    region = scope_lookup(frontend.sema.global, "run")->decl->as.assign.value;
    call = *(ASTNode **)array_get(region->as.func.body->as.block.stmts, 2);
    value = (ConcurrencyTransfer){*(ASTNode **)array_get(call->as.call.args, 0), call->as.call.callee->type->params[0]};
    assert(concurrency_require_transfers(&frontend.sema, region, &value, 1));
    /* The capture-edge buffer adds an eighth mandatory allocation. */
    for (size_t i = 0; i < 8; i++) {
        allocations = 0; refuse = i;
        bool result = concurrency_require_transfers(&frontend.sema, region, &value, 1);
        refuse = SIZE_MAX;
        assert(!result);
        DiagEntry *entry = array_get(frontend.diag.entries, frontend.diag.entries->length - 1);
        assert(strstr(entry->message, "out of memory"));
        assert(concurrency_require_transfers(&frontend.sema, region, &value, 1));
    }
    frontend_free(&frontend);
    puts("handoff allocation failures reject without stale approval, leaks or changes to the checked AST");
    return 0;
}

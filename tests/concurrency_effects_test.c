#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "compiler/frontend.h"
#include "compiler/concurrency.h"
#include "native/native.h"

static ASTNode *worker(Frontend *frontend) {
    Symbol *symbol = scope_lookup(frontend->sema.global, "worker");
    assert(symbol && symbol->decl && symbol->decl->kind == AST_ASSIGN);
    return symbol->decl->as.assign.value;
}
static void check(const char *source, uint32_t required, uint32_t excluded) {
    Frontend frontend;
    frontend_init(&frontend);
    frontend.natives = native_catalog();
    diag_set_capture(&frontend.diag, true);
    if (!frontend_run(&frontend, "effects.oby", strdup(source))) {
        fprintf(stderr, "invalid effect fixture:\n%s", source);
        for (size_t i = 0; i < array_length(frontend.diag.entries); i++)
            fprintf(stderr, "%s\n", ((DiagEntry *)array_get(frontend.diag.entries, i))->message);
        abort();
    }
    ASTNode *function = worker(&frontend);
    uint32_t effects = concurrency_callable_effects(&frontend.sema, function);
    if ((effects & required) != required || (effects & excluded)) {
        fprintf(stderr, "effects %u require %u exclude %u in:\n%s", effects, required, excluded, source);
        abort();
    }
    assert(function->sema.concurrency_checked);
    if (effects) {
        assert(!concurrency_require_callable(&frontend.sema, function, CONCURRENCY_ALL_EFFECTS));
        assert(frontend.diag.entries->length && frontend.sema.had_error);
        DiagEntry *entry = array_get(frontend.diag.entries, frontend.diag.entries->length - 1);
        assert(!strcmp(entry->file, "effects.oby") && strstr(entry->message, "checked callable reaches"));
    } else assert(concurrency_require_callable(&frontend.sema, function, CONCURRENCY_ALL_EFFECTS));
    frontend_free(&frontend);
}
static void capture_cases(void) {
    const char *sources[] = {
        "make := (int n) -> () -> int { return () -> int { return n } }\n",
        "make := (String text) -> () -> int { return () -> int { return text.length } }\n",
        "make := (move String text) -> () -> int { return () [move text] -> int { return text.length } }\n"
    };
    uint32_t expected[] = {0, CONCURRENCY_BORROWED_CAPTURE, CONCURRENCY_OWNERSHIP_REVIEW};
    for (size_t i = 0; i < sizeof sources / sizeof *sources; i++) {
        Frontend frontend;
        frontend_init(&frontend); frontend.natives = native_catalog();
        assert(frontend_run(&frontend, "captures.oby", strdup(sources[i])));
        ASTNode *make = scope_lookup(frontend.sema.global, "make")->decl->as.assign.value;
        ASTNode *ret = *(ASTNode **)array_get(make->as.func.body->as.block.stmts, 0);
        assert(ret->kind == AST_RETURN && ret->as.ret.value->kind == AST_FUNC_LITERAL);
        ASTNode *closure = ret->as.ret.value;
        assert(closure->sema.concurrency_checked && concurrency_callable_effects(&frontend.sema, closure) == expected[i]);
        assert(concurrency_callable_effects(&frontend.sema, make) == 0); /* constructing is not invoking */
        frontend_free(&frontend);
    }
}
static void native_contracts(void) {
    Frontend frontend;
    frontend_init(&frontend); frontend.natives = native_catalog();
    diag_set_capture(&frontend.diag, true);
    assert(frontend_run(&frontend, "review.oby", strdup("worker := () { print(\"hello\") }\n")));
    ASTNode *function = worker(&frontend);
    assert(concurrency_callable_effects(&frontend.sema, function) == CONCURRENCY_NATIVE_UNREVIEWED);
    const NativeDecl *declaration = native_catalog_at(&frontend.sema.natives, native_catalog_find(&frontend.sema.natives, "io_print"));
    assert(declaration);
    ConcurrencyNativeContract contract = {*declaration, 0};
    assert(concurrency_analyze(&frontend.sema, &contract, 1));
    assert(concurrency_callable_effects(&frontend.sema, function) == 0);
    contract.effects = CONCURRENCY_MAIN_THREAD;
    assert(concurrency_analyze(&frontend.sema, &contract, 1));
    assert(concurrency_callable_effects(&frontend.sema, function) == CONCURRENCY_MAIN_THREAD);
    contract.declaration.returns_owned = !declaration->returns_owned;
    assert(concurrency_analyze(&frontend.sema, &contract, 1));
    assert(concurrency_callable_effects(&frontend.sema, function) == CONCURRENCY_NATIVE_UNREVIEWED);
    contract.declaration = *declaration;
    contract.declaration.abi_hash++;
    assert(concurrency_analyze(&frontend.sema, &contract, 1));
    assert(concurrency_callable_effects(&frontend.sema, function) == CONCURRENCY_NATIVE_UNREVIEWED);
    contract.declaration = *declaration;
    contract.declaration.signature = "(int) -> void";
    assert(concurrency_analyze(&frontend.sema, &contract, 1));
    assert(concurrency_callable_effects(&frontend.sema, function) == CONCURRENCY_NATIVE_UNREVIEWED);
    contract.declaration = *declaration; contract.effects = UINT32_MAX;
    assert(concurrency_analyze(&frontend.sema, &contract, 1));
    assert(concurrency_callable_effects(&frontend.sema, function) == CONCURRENCY_NATIVE_UNREVIEWED);
    assert(concurrency_analyze(&frontend.sema, NULL, 0));
    assert(concurrency_callable_effects(&frontend.sema, function) == CONCURRENCY_NATIVE_UNREVIEWED);
    /* A failed rerun must invalidate the preceding successful proof. */
    frontend.sema.concurrency_epoch = UINT64_MAX;
    assert(!concurrency_analyze(&frontend.sema, &contract, 1));
    assert(concurrency_callable_effects(&frontend.sema, function) == CONCURRENCY_UNKNOWN);
    frontend_free(&frontend);
}
int main(void) {
    check("worker := (int n) -> int { return n * 2 }\n", 0, CONCURRENCY_ALL_EFFECTS);
    check("helper := (int n) -> int { return n * 2 }\nalias := helper\nworker := (int n) -> int { return $alias(n) }\n", 0, CONCURRENCY_ALL_EFFECTS);
    check("worker := (int n) -> int { if n <= 0 { return 0 }; return worker(n - 1) }\n", 0, CONCURRENCY_ALL_EFFECTS);
    check("counter := 1\nleaf := () -> int { return $counter }\nworker := () -> int { return leaf() }\n", CONCURRENCY_GLOBAL_READ, CONCURRENCY_GLOBAL_WRITE);
    check("counter := 1\nleaf := () { $counter += 1 }\nworker := () { leaf() }\n", CONCURRENCY_GLOBAL_WRITE, 0);
    check("counter := 1\na := (int n) -> int { if n <= 0 { return $counter }; return b(n - 1) }\nb := (int n) -> int { return a(n) }\nworker := () -> int { return b(1) }\n", CONCURRENCY_GLOBAL_READ, 0);
    check("helper := <T>(T n) -> T { return n }\nworker := (int n) -> int { return helper(n) }\n", 0, CONCURRENCY_ALL_EFFECTS);
    check("helper := <Args...>(Args... values) {}\nworker := () { helper(1, 2.0) }\n", 0, CONCURRENCY_ALL_EFFECTS);
    check("worker := ((int) -> int operation, int n) -> int { return operation(n) }\n", CONCURRENCY_INDIRECT_CALL, 0);
    check("worker := (int n) -> int { operation := (int x) -> int { return x * 2 }; return operation(n) }\n", 0, CONCURRENCY_ALL_EFFECTS);
    check("worker := () -> int { operation := () -> int { return 1 }; operation = () -> int { return 2 }; return operation() }\n", CONCURRENCY_INDIRECT_CALL, 0);
    check("target := () -> int { return 1 }\ntarget = () -> int { return 2 }\nworker := () -> int { return target() }\n", CONCURRENCY_GLOBAL_READ | CONCURRENCY_INDIRECT_CALL, 0);
    check("Ops := type {}\nOps::operation := () -> int { return 1 }\nOps::operation = () -> int { return 2 }\nworker := () -> int { return Ops::operation() }\n", CONCURRENCY_GLOBAL_READ | CONCURRENCY_INDIRECT_CALL, 0);
    check("Ops := type { ::value := 1 }\nworker := () { Ops::value = 2 }\n", CONCURRENCY_GLOBAL_WRITE, 0);
    check("worker := (ref<int> pointer) -> int { return pointer }\n", CONCURRENCY_REFERENCE_MEMORY, 0);
    check("worker := () { print(\"hello\") }\n", CONCURRENCY_NATIVE_UNREVIEWED, 0);
    check("Box := type { value := 1 }\nworker := () -> Box { return {} }\n", CONCURRENCY_UNKNOWN, 0);
    check("Box := type { read := () -> int { return 1 } }\nworker := (Box value) -> int { return value.read() }\n", CONCURRENCY_INDIRECT_CALL, 0);
    check("Box := type { value := 1 }\nBox box = {}\nworker := () { $box.value = 2 }\n", CONCURRENCY_GLOBAL_WRITE, 0);
    capture_cases(); native_contracts();
    assert(concurrency_callable_effects(NULL, NULL) == CONCURRENCY_UNKNOWN);
    puts("concurrency summaries propagate effects, reject unproven targets and match exact native reviews without restricting ordinary code");
    return 0;
}

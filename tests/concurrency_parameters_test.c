#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "compiler/frontend.h"
#include "compiler/concurrency.h"
#include "native/native.h"
static void unused(void *arguments, void *result) { (void)arguments; (void)result; }

static void check(const char *source, size_t index, uint32_t required, bool scoped) {
    Frontend frontend;
    frontend_init(&frontend); frontend.natives = native_catalog();
    diag_set_capture(&frontend.diag, true);
    if (!frontend_run(&frontend, "parameters.oby", strdup(source))) {
        fprintf(stderr, "invalid parameter fixture:\n%s", source);
        for (size_t i = 0; i < array_length(frontend.diag.entries); i++)
            fprintf(stderr, "%s\n", ((DiagEntry *)array_get(frontend.diag.entries, i))->message);
        abort();
    }
    ASTNode *function = scope_lookup(frontend.sema.global, "inspect")->decl->as.assign.value;
    uint32_t actual = concurrency_parameter_effects(&frontend.sema, function, index);
    if ((actual & required) != required || concurrency_parameter_is_scoped(&frontend.sema, function, index) != scoped) {
        fprintf(stderr, "parameter flags %u expected %u scoped %d\n%s", actual, required, scoped, source);
        abort();
    }
    assert(concurrency_parameter_effects(&frontend.sema, function, index) == actual);
    assert(concurrency_analyze(&frontend.sema, NULL, 0));
    assert(concurrency_parameter_effects(&frontend.sema, function, index) == actual);
    assert(concurrency_parameter_effects(&frontend.sema, function, 9999) == CONCURRENCY_PARAMETER_UNKNOWN);
    frontend_free(&frontend);
}
int main(void) {
    assert(native_add("parameter_keep", unused, "(ref<int>) -> void"));
    check("inspect := (int[] values) -> int { return values.length }", 0, CONCURRENCY_PARAMETER_READ, true);
    check("inspect := (ref<int> value) { value += 1 }", 0, CONCURRENCY_PARAMETER_WRITE_INLINE, true);
    check("inspect := (int[] values) { values[0] = 42 }", 0, CONCURRENCY_PARAMETER_WRITE_INLINE, true);
    check("inspect := (int[] values) { values.push(42) }", 0, CONCURRENCY_PARAMETER_WRITE_GRAPH, false);
    check("inspect := (move int[] values) {}", 0, CONCURRENCY_PARAMETER_CONSUME, false);
    check("inspect := (int[] values) -> ref<int> { return values[0] }", 0, CONCURRENCY_PARAMETER_RETURN_ALIAS, false);
    check("ref<int[]> saved = null\ninspect := (int[] values) { $saved = values }", 0, CONCURRENCY_PARAMETER_RETAIN, false);
    check("inspect := (int[] values) { reader := () -> int { return values.length } }", 0, CONCURRENCY_PARAMETER_RETAIN, false);
    check("keep := extern parameter_keep(ref<int> value)\ninspect := (ref<int> value) { keep(value) }", 0, CONCURRENCY_PARAMETER_UNKNOWN, false);
    check("length := (int[] values) -> int { return values.length }\ninspect := (int[] values) -> int { return length(values) }", 0, CONCURRENCY_PARAMETER_READ, true);
    check("view := (int[] values) -> ref<int> { return values[0] }\ninspect := (int[] values) -> int { return view(values) }", 0, CONCURRENCY_PARAMETER_READ, true);
    check("view := (int[] values) -> ref<int> { return values[0] }\ninspect := (int[] values) -> ref<int> { return view(values) }", 0, CONCURRENCY_PARAMETER_RETURN_ALIAS, false);
    check("inspect := (int[] values, int n) -> int { if n <= 0 { return values.length }; return inspect(values, n - 1) }", 0, CONCURRENCY_PARAMETER_UNKNOWN, false);
    check("inspect := (int[] values) -> int { sum := 0; for (i := 0; i < values.length; i += 1) { sum += values[i] }; return sum }", 0, CONCURRENCY_PARAMETER_READ, true);
    check("Holder := type { ref<int> slot = null }\ninspect := (ref<int> value) { Holder holder = { slot = value } }", 0, CONCURRENCY_PARAMETER_RETAIN, false);
    check("inspect := (int[] values) -> String { return \"length ${values.length}\" }", 0, CONCURRENCY_PARAMETER_READ, true);
    check("ref<int[]> saved = null\ninspect := (int[] values, int[] other, int n) { alias := other; for (i := 0; i < n; i += 1) { $saved = alias; alias = values } }", 0, CONCURRENCY_PARAMETER_RETAIN, false);
    check("length := (int[] values) -> int { return values.length }\nother := length\ninspect := (int[] values) -> int { return $other(values) }", 0, CONCURRENCY_PARAMETER_READ, true);
    puts("parameter contracts prove scoped reads/inline writes and propagate retention, returned loans, graph writes and unknown calls");
    return 0;
}

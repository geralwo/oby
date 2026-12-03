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
static void check_borrows(const char *source, uint32_t required, uint32_t forbidden, bool group) {
    Frontend frontend;
    frontend_init(&frontend); frontend.natives = native_catalog();
    diag_set_capture(&frontend.diag, true);
    if (!frontend_run(&frontend, "protected.oby", strdup(source))) {
        fprintf(stderr, "invalid protected fixture:\n%s", source);
        for (size_t i = 0; i < array_length(frontend.diag.entries); i++)
            fprintf(stderr, "%s\n", ((DiagEntry *)array_get(frontend.diag.entries, i))->message);
        abort();
    }
    ASTNode *function = scope_lookup(frontend.sema.global, "inspect")->decl->as.assign.value;
    for (int generation = 0; generation < 2; generation++) {
        uint32_t actual = group ? concurrency_scoped_borrows(&frontend.sema, function) :
            concurrency_scoped_parameter_effects(&frontend.sema, function, 0);
        if ((actual & required) != required || (actual & forbidden)) {
            fprintf(stderr, "protected flags %u require %u forbid %u\n%s", actual, required, forbidden, source);
            abort();
        }
        assert((group ? concurrency_scoped_borrows(&frontend.sema, function) :
            concurrency_scoped_parameter_effects(&frontend.sema, function, 0)) == actual);
        /* A stricter callback query must not poison ordinary handoff facts. */
        (void)concurrency_parameter_effects(&frontend.sema, function, 0);
        assert(concurrency_analyze(&frontend.sema, NULL, 0));
    }
    frontend_free(&frontend);
}
static void check_protected(const char *source, uint32_t required, uint32_t forbidden) {
    check_borrows(source, required, forbidden, false);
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
    uint32_t unsafe = CONCURRENCY_PARAMETER_RETAIN | CONCURRENCY_PARAMETER_RETURN_ALIAS |
        CONCURRENCY_PARAMETER_CONSUME | CONCURRENCY_PARAMETER_UNKNOWN | CONCURRENCY_PARAMETER_WRITE_GRAPH;
    check_protected("inspect := (ref<int> value) -> int { value += 1; return value }",
        CONCURRENCY_PARAMETER_WRITE_INLINE, unsafe);
    check_protected("Box := type { count := 0 }\ninspect := (ref<Box> box) -> int { box.count += 1; return box.count }",
        CONCURRENCY_PARAMETER_WRITE_INLINE, unsafe);
    check_protected("inspect := (ref<int[]> values) -> String { return \"length ${values.length}\" }",
        CONCURRENCY_PARAMETER_READ, unsafe);
    check_protected("read := (ref<int> value) -> int { return value }\ninspect := (ref<int[]> values) -> int { return read(values[0]) }",
        CONCURRENCY_PARAMETER_READ, unsafe);
    check_protected("inspect := (ref<int[]> values) -> ref<int> { return values[0] }",
        CONCURRENCY_PARAMETER_RETURN_ALIAS, 0);
    check_protected("Holder := type { ref<int> slot = null }\ninspect := (ref<int[]> values) -> Holder { Holder holder = { slot = values[0] }; return move holder }",
        CONCURRENCY_PARAMETER_RETAIN, 0);
    check_protected("ref<int> other = null\ninspect := (ref<int> value) -> int { return $other + value }",
        CONCURRENCY_PARAMETER_UNKNOWN, 0);
    check_protected("ref<int> other = null\nhelper := (ref<int> value) -> int { return $other + value }\ninspect := (ref<int> value) -> int { return helper(value) }",
        CONCURRENCY_PARAMETER_UNKNOWN, 0);
    check_protected("ref<int> other = null\nhelper := () -> int { return $other }\ninspect := (ref<int> value) -> int { return helper() + value }",
        CONCURRENCY_PARAMETER_UNKNOWN, 0);
    check_borrows("inspect := (ref<int> a, ref<int> b) -> int { a += 1; return a + b }",
        CONCURRENCY_PARAMETER_WRITE_INLINE, unsafe, true);
    check_borrows("helper := (ref<int> a, ref<int> b) { a += b }\ninspect := (ref<int> a, ref<int> b) { helper(a, b) }",
        CONCURRENCY_PARAMETER_WRITE_INLINE, unsafe, true);
    check_borrows("view := (ref<int> a, ref<int> b) -> ref<int> { return b }\ninspect := (ref<int> a, ref<int> b) -> int { return view(a, b) + 1 }",
        CONCURRENCY_PARAMETER_READ, unsafe, true);
    check_borrows("view := (ref<int> a, ref<int> b) -> ref<int> { return b }\ninspect := (ref<int> a, ref<int> b) -> ref<int> { return view(a, b) }",
        CONCURRENCY_PARAMETER_RETURN_ALIAS, 0, true);
    check_borrows("ref<int> other = null\nhelper := (ref<int> a, ref<int> b) -> int { return a + b + $other }\ninspect := (ref<int> a, ref<int> b) -> int { return helper(a, b) }",
        CONCURRENCY_PARAMETER_UNKNOWN, 0, true);
    puts("parameter contracts prove scoped reads/inline writes and propagate retention, returned loans, graph writes and unknown calls");
    return 0;
}

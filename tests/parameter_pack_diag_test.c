#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "compiler/frontend.h"
#include "native/native.h"

int main(void) {
    static const struct { const char *source, *error; } cases[] = {
        { "f := <Args..., T>(T x) {}\n", "a type parameter pack must be last" },
        { "f := <Args...>(Args... a, Args... b) {}\n", "only one value parameter pack" },
        { "f := <Args...>(Args... a = 0) {}\n", "cannot have defaults" },
        { "f := <Args...>(Args... a, int b = 0) {}\n", "cannot have defaults" },
        { "f := <Args...>(Args a) {}\n", "must be expanded" },
        { "type Fn<Args...> = Args\n", "must be expanded" },
        { "f := (int... values) {}\n", "requires a declared type parameter pack" },
        { "f := (int n) {}\nf(1...)\n", "requires a declared value parameter pack" },
        { "f := (int n) {}\na := [1]\nf(a...)\n", "requires a declared value parameter pack" },
        { "f := <Args...>(Args... a) { print(a) }\nf(1)\n", "must be expanded" },
        { "f := <Args...>(Args... a, String tail) {}\nf(1, 2)\n", "expected 'String'" },
        { "f := <Args...>(Args... a, int tail) {}\nf()\n", "expects at least 1 argument" },
        { "type Fn<R, Args...> = (Args...) -> R\n"
          "f := <R, Args...>(Args... a, Fn<R, Args...> op) -> R { return op(a...) }\n"
          "g := (String s) -> int { return s.length }\nf(21, g)\n", "cannot be both" },
        { "type Fn<R, Args...> = (Args...) -> R\n"
          "f := <R, Args...>(Args... a, Fn<R, Args...> op) -> R { return op(a...) }\n"
          "f(21)\n", "expected a function" },
        { "f := <Args...>() -> Args... {}\n", "only expand inside a type list" },
        { "type Fixed<T> = (T) -> int\nFixed<> f = null\n", "expects 1 type argument" },
        { "f := <Args...>(Args... a) {\n"
          "  inner := (int a) { print(a...) }\n  inner(1)\n}\nf(2)\n",
          "requires a declared value parameter pack" },
        { "f := <T>(T value) -> T { return value }\n"
          "text := \"value ${42}\"\nf(text)\n", "ownership requires an owning binding" },
        { "type Consumer<R, Args...> = (move Args...) -> R\n"
          "f := <R, Args...>(Args... values, Consumer<R, Args...> op) -> R { return op(values...) }\n"
          "length := (move String text) -> int { return text.length }\n"
          "f(\"value ${42}\", length)\n", "ownership requires an owning binding" },
    };
    int failures = 0;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        size_t length = strlen(cases[i].source);
        char *source = malloc(length + 1);
        if (!source) return 1;
        memcpy(source, cases[i].source, length + 1);
        Frontend fe;
        frontend_init(&fe);
        fe.natives = native_catalog();
        diag_set_capture(&fe.diag, true);
        bool ok = frontend_run(&fe, "packs.oby", source), found = false;
        for (size_t j = 0; j < array_length(fe.diag.entries); j++) {
            DiagEntry *entry = array_get(fe.diag.entries, j);
            if (entry->severity == 1 && strstr(entry->message, cases[i].error)) found = true;
        }
        if (ok || !found) {
            printf("FAIL: pack case %zu expected %s\n%s", i, cases[i].error, cases[i].source);
            for (size_t j = 0; j < array_length(fe.diag.entries); j++) {
                DiagEntry *entry = array_get(fe.diag.entries, j);
                printf("  %s\n", entry->message);
            }
            failures++;
        }
        frontend_free(&fe);
    }
    if (failures) return 1;
    puts("parameter pack diagnostics ok");
    return 0;
}

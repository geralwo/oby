#include "native/native.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "compiler/frontend.h"

int main(void) {
    static const struct { const char *source, *error; } cases[] = {
        { "x := 1 ? 2\n", "in a conditional expression" },
        { "x := 1 ? : 2\n", "unexpected ':'" },
        { "x := 1 ? 2 :\n", "unexpected end of file" },
        { "x := 1 ? 2 : \"no\"\n", "incompatible conditional branches" },
        { "noop := () {}\nx := noop() ? 1 : 2\n", "'void' as a condition" },
        { "vec2i v = [1, 2]\nx := v ? 1 : 2\n", "cannot test struct value" },
        { "noop := () {}\nx := 1 ? noop() : 2\n", "branches must produce values" },
        { "noop := () {}\nx := 1 ? 2 : noop()\n", "branches must produce values" },
        { "x := 1 ? 2 : missing\n", "unknown name 'missing'" },
        { "byte x = 1 ? 256 : 0\n", "does not fit" },
        { "byte x = 1 ? 0 : -1\n", "does not fit" },
        { "int x = 1 ? 2 : \"no\"\n", "conditional branch does not match" },
        { "Left := type {}\nRight := type {}\nLeft a = {}\nRight b = {}\nx := 1 ? a : b\n", "incompatible conditional branches" },
        { "Left := enum { Item }\nRight := enum { Item }\nx := 1 ? Left::Item : Right::Item\n", "incompatible conditional branches" },
        { "f := (int x = 1 ? 2 : 3) {}\n", "literal or enum constant" },
    };
    int failures = 0;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        char *source = malloc(strlen(cases[i].source) + 1);
        if (!source) return 1;
        strcpy(source, cases[i].source);
        Frontend fe;
        frontend_init(&fe);
    fe.natives = native_catalog();
        diag_set_capture(&fe.diag, true);
        bool ok = frontend_run(&fe, "conditional.oby", source), found = false;
        for (size_t j = 0; j < array_length(fe.diag.entries); j++) {
            DiagEntry *e = array_get(fe.diag.entries, j);
            if (e->severity == 1 && strstr(e->message, cases[i].error)) found = true;
        }
        if (ok || !found) {
            printf("FAIL: conditional case %zu expected %s\n%s", i, cases[i].error, cases[i].source);
            for (size_t j = 0; j < array_length(fe.diag.entries); j++) {
                DiagEntry *e = array_get(fe.diag.entries, j);
                printf("  %s\n", e->message);
            }
            failures++;
        }
        frontend_free(&fe);
    }
    if (failures) return 1;
    puts("conditional diagnostics ok");
    return 0;
}

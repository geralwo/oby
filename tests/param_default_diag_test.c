#include "native/native.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "compiler/frontend.h"

/* Isolate each rejection: one unrelated error must not make the rest pass. */
int main(void) {
    static const struct { const char *source, *error; } cases[] = {
        { "f := (int a = 1, int b) {}\n", "required parameter cannot follow" },
        { "f := (int a = \"bad\") {}\n", "default does not match" },
        { "f := (byte a = 256) {}\n", "does not fit" },
        { "f := (int a = 1 + 2) {}\n", "literal or enum constant" },
        { "f := (int[] a = [1, 2]) {}\n", "literal or enum constant" },
        { "f := (int a, int b = a) {}\n", "literal or enum constant" },
        { "n := 1\nf := (int a = $n) {}\n", "literal or enum constant" },
        { "g := () -> int { return 1 }\nf := (int a = g()) {}\n", "literal or enum constant" },
        { "f := <T>(T a = 1 + 2) {}\n", "literal or enum constant" },
        { "f := (int a, int b = 2) {}\nf()\n", "expected 2 arguments" },
        { "f := (int a = 1) {}\nf(1, 2)\n", "expected 1 argument" },
        { "f := (int a = 1) {}\ng := f\ng()\n", "expected 1 argument" },
        { "f := ((int) -> void cb) { cb() }\n", "expected 1 argument" },
        { "(int) -> void f = (int a = 1) {}\nf()\n", "expected 1 argument" },
        { "Counter := type { f := (int a = 1) {} }\nCounter c = {}\ng := c.f\ng()\n", "expected 1 argument" },
        { "f := <T>(T a = 0) -> T { return a }\nf()\n", "cannot infer type parameter" },
        { "f := <T>(T a = 0) -> T { return a }\nf<String>()\n", "default does not match" },
        { "f := <T>(T a = 0) -> T { return a }\nf<int>(1, 2)\n", "expects 1 argument" },
        { "f := (int a, int b = 0) {}\nf := (int a, String b = \"\") {}\nf(1)\n", "ambiguous overload" },
        { "f := (int a, int b = 0) {}\nf := (uint a, String b = \"\") {}\nf('A')\n", "ambiguous overload" },
        { "extern print(String s = \"hello\")\n", "extern parameters cannot have defaults" },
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
        bool ok = frontend_run(&fe, "defaults.oby", source), found = false;
        for (size_t j = 0; j < array_length(fe.diag.entries); j++) {
            DiagEntry *e = array_get(fe.diag.entries, j);
            if (e->severity == 1 && strstr(e->message, cases[i].error)) found = true;
        }
        if (ok || !found) {
            printf("FAIL: default case %zu expected %s\n%s", i, cases[i].error, cases[i].source);
            for (size_t j = 0; j < array_length(fe.diag.entries); j++) {
                DiagEntry *e = array_get(fe.diag.entries, j);
                printf("  %s\n", e->message);
            }
            failures++;
        }
        frontend_free(&fe);
    }
    if (failures) return 1;
    puts("parameter default diagnostics ok");
    return 0;
}

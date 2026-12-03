#include "native/native.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "compiler/frontend.h"

int main(void) {
    static const struct { const char *source, *error; } cases[] = {
        { "x = 1\n", "use ':=' to declare" },
        { "f := () { x = 1 }\n", "use ':=' to declare" },
        { "x := 1\nx := 2\n", "already declared" },
        { "f := () { x := 1; x := 2 }\n", "already declared" },
        { "f := (int x) -> int { return x }\nf := (int y) -> int { return y }\n", "already declared" },
        { "Counter := type { n := 0; n := 1 }\n", "already declared" },
        { "n := 0\nf := () { n = 1 }\n", "write it as '$n'" },
        { "n := 0\nf := () -> int { return n }\n", "read it as '$n'" },
        { "f := () { $missing = 1 }\n", "use ':=' to declare" },
        { "f := () { local x = 1 }\n", "'local' was removed" },
        { "Counter := type { n := 0; ::get := () -> int { return n } }\n", "requires an instance receiver" },
        { "Counter := type { n := 0; get := () -> int { return Counter.n } }\n", "use '::'" },
        { "Counter := type { ::get := (Counter c) -> int { return 1 } }\nCounter c = {}\nx := c.get()\n", "static member" },
        { "Counter := type { get := () -> int { return 1 } }\nCounter c = {}\nx := Counter::get(c)\n", "instance member" },
        { "f := (int) -> int { return 1 }\n", "a parameter needs a type and a name" },
        { "self := 1\n", "'self' is reserved" },
        { "Counter := type { n = 0 }\n", "use ':=' to declare an inferred member" },
        { "(() -> int) action = () -> int { return 1 }\nf := () -> int { return action() }\n", "read it as '$action'" },
        { "C = type {}\n", "use ':=' to declare a type" },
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
        bool ok = frontend_run(&fe, "syntax.oby", source), found = false;
        for (size_t j = 0; j < array_length(fe.diag.entries); j++) {
            DiagEntry *e = array_get(fe.diag.entries, j);
            if (e->severity == 1 && strstr(e->message, cases[i].error)) found = true;
        }
        if (ok || !found) {
            printf("FAIL: case %zu expected %s\n", i, cases[i].error);
            for (size_t j = 0; j < array_length(fe.diag.entries); j++) {
                DiagEntry *e = array_get(fe.diag.entries, j);
                printf("  %s\n", e->message);
            }
            failures++;
        }
        frontend_free(&fe);
    }
    if (failures) return 1;
    puts("syntax diagnostics ok");
    return 0;
}

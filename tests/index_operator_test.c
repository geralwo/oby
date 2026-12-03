#include "native/native.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "compiler/frontend.h"

/* Require the intended diagnostics: a crash or an unrelated compile error
   must not count as successful rejection of indexed writes or bad keys. */
int main(void) {
    static const struct {
        const char *source;
        const char *message;
    } cases[] = {
        { "s := \"abc\"\n"
        "s[0] = 'x'\n", "read-only '[]' overload" },
        { "s := \"abc\"\n"
        "s[0] += 1\n", "read-only '[]' overload" },
        { "Box := type { [] := (int i) -> int { return i } }\n"
        "Box b = {}\n"
        "b[0] = 1\n", "read-only '[]' overload" },
        { "Box := type { [] := (int i) -> int { return i } }\n"
        "Box b = {}\n"
        "b[0] += 1\n", "read-only '[]' overload" },
        { "s := \"abc\"\n"
        "x := s[\"key\"]\n", "no matching '[]' operator" },
        { "s := \"abc\"\n"
        "x := s[1.5]\n", "no matching '[]' operator" },
        { "Box := type {}\n"
        "Box b = {}\n"
        "x := b[0]\n", "cannot index a value" },
        { "Box := type {\n"
        " ::[] := (Box b, int i) -> int { return i }\n"
        " ::[] := (Box b, int i) -> int { return i }\n"
        "}\n"
        "Box b = {}\n"
        "x := b[0]\n", "ambiguous operator for '[]'" },
    };
    int failures = 0;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        size_t len = strlen(cases[i].source);
        char *source = malloc(len + 1);
        if (!source) return 1;
        memcpy(source, cases[i].source, len + 1);

        Frontend fe;
        frontend_init(&fe);
    fe.natives = native_catalog();
        diag_set_capture(&fe.diag, true);
        bool ok = frontend_run(&fe, "index-test.oby", source);
        bool found = false;
        for (size_t j = 0; j < array_length(fe.diag.entries); j++) {
            DiagEntry *entry = array_get(fe.diag.entries, j);
            if (entry->severity == 1 && strstr(entry->message, cases[i].message))
                found = true;
        }
        if (ok || !found) {
            printf("FAIL: case %zu expected %s\n", i, cases[i].message);
            failures++;
        }
        frontend_free(&fe);
    }
    if (failures) return 1;
    puts("index operator diagnostics ok");
    return 0;
}

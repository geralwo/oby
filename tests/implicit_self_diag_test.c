#include "compiler/frontend.h"
#include "native/native.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(void) {
    const struct { const char *name, *source, *error; } cases[] = {
        { "static read", "Counter := type { value := 0; ::bad := () -> int { return value } }\n", "requires an instance receiver" },
        { "static parameter is not self", "Counter := type { value := 0; ::bad := (Counter c) -> int { return value } }\n", "requires an instance receiver" },
        { "unrelated generic has no caller receiver", "read := <T>(T x) -> int { return value }; Counter := type { value := 1; get := () -> int { return read(1) } }; Counter c = {}; n := c.get()\n", "unknown name" },
        { "private access still checked", "Other := type { private value := 1 }; Counter := type { Other other = {}; get := () -> int { return other.value } }\n", "is private to type" },
        { "global values stay explicit", "value := 1; Counter := type { get := () -> int { return value } }\n", "read it as '$value'" },
        { "unknown write stays an error", "Counter := type { set := () { missing = 1 } }\n", "use ':=' to declare" },
        { "anonymous callback has no receiver", "box := { value := 1; get := () -> int { return value } }\n", "requires an instance receiver" },
    };
    int failures = 0;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        Frontend fe;
        frontend_init(&fe);
        fe.natives = native_catalog();
        diag_set_capture(&fe.diag, true);
        char *source = malloc(strlen(cases[i].source) + 1);
        if (!source) return 1;
        strcpy(source, cases[i].source);
        bool ok = frontend_run(&fe, "implicit_self.oby", source), found = false;
        for (size_t j = 0; j < array_length(fe.diag.entries); j++) {
            DiagEntry *entry = array_get(fe.diag.entries, j);
            if (entry->severity == 1 && strstr(entry->message, cases[i].error)) found = true;
        }
        if (ok || !found) {
            fprintf(stderr, "FAIL: %s\n", cases[i].name);
            for (size_t j = 0; j < array_length(fe.diag.entries); j++) {
                DiagEntry *entry = array_get(fe.diag.entries, j);
                fprintf(stderr, "  %s\n", entry->message);
            }
            failures++;
        }
        frontend_free(&fe);
    }
    if (failures) return 1;
    puts("implicit self diagnostics ok");
    return 0;
}

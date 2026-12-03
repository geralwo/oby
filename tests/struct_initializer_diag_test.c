#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "compiler/frontend.h"
#include "native/native.h"

int main(void) {
    static const struct { const char *source, *message; } cases[] = {
        {"Single := struct { int value }\ns := Single(1, 2)\n", "expects 1 argument, got 2"},
        {"Color := struct { byte r; byte g; byte b; byte a }\nc := Color(1, 2, 3)\n", "expects 4 arguments, got 3"},
        {"InitPair := struct int[2]\np := InitPair(1, 2, 3)\n", "expects 2 arguments, got 3"},
        {"Color := struct { byte r; byte g; byte b; byte a }\nc := Color(256, 2, 3, 4)\n", "does not fit 'byte'"},
        {"Color := struct { byte r; byte g; byte b; byte a }\nc := Color(1, 2, 3, \"wrong\")\n", "expects 'byte'"},
        {"Small := struct { byte value }\nint number = 4\ns := Small(number)\n", "expects 'byte'"},
        {"Hidden := struct { private int value }\nh := Hidden(3)\n", "private"},
        {"Hidden := struct int[2] { private x := Hidden[0]; y := Hidden[1] }\nh := Hidden(1, 2)\n", "private"},
        {"Point := struct { float x; float y }\nHolder := struct { Point pos }\nh := Holder([1, 2, 3])\n", "needs 2 elements"},
        {"Kind := enum { First = 1 }\nTagged := struct { Kind kind }\nt := Tagged(1)\n", "expects 'Kind'"},
        {"Holder := struct { ref<int> pointer }\nh := Holder(42)\n", "addressable storage"},
        {"InitPair := struct int[2]\np := InitPair(1, 2)\ncopy := InitPair(p)\n", "expects 2 arguments, got 1"},
    };
    unsigned failed = 0;
    for (size_t i = 0; i < sizeof cases / sizeof *cases; i++) {
        size_t length = strlen(cases[i].source);
        char *source = malloc(length + 1);
        if (!source) return 1;
        memcpy(source, cases[i].source, length + 1);
        Frontend fe;
        frontend_init(&fe);
        fe.natives = native_catalog();
        diag_set_capture(&fe.diag, true);
        bool ok = frontend_run(&fe, "struct-initializer.oby", source);
        bool found = false;
        for (size_t j = 0; j < array_length(fe.diag.entries); j++) {
            DiagEntry *entry = array_get(fe.diag.entries, j);
            if (entry->severity == 1 && strstr(entry->message, cases[i].message)) found = true;
        }
        if (ok || !found) {
            printf("FAIL struct initializer case %zu: expected %s\n", i, cases[i].message);
            for (size_t j = 0; j < array_length(fe.diag.entries); j++)
                printf("  %s\n", ((DiagEntry *)array_get(fe.diag.entries, j))->message);
            failed++;
        }
        frontend_free(&fe);
    }
    if (failed) return 1;
    puts("struct initializer diagnostics ok");
    return 0;
}

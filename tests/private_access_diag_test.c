#include "compiler/frontend.h"
#include "native/native.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(void) {
    const struct { const char *name; const char *source; const char *expected; } cases[] = {
    { "field read", "Vault := type { private x := 1 }; Vault a = {}; n := a.x\n", "is private to type" },
    { "field write", "Vault := type { private x := 1 }; Vault a = {}; a.x = 2\n", "is private to type" },
    { "compound write", "Vault := type { private x := 1 }; Vault a = {}; a.x += 2\n", "is private to type" },
    { "static read", "Vault := type { private int ::x = 0 }; n := Vault::x\n", "is private to type" },
    { "static write", "Vault := type { private int ::x = 0 }; Vault::x = 2\n", "is private to type" },
    { "instance call", "Vault := type { private f := () -> int { return 1 } }; Vault a = {}; n := a.f()\n", "is private to type" },
    { "method reference", "Vault := type { private f := () -> int { return 1 } }; Vault a = {}; f := a.f\n", "is private to type" },
    { "static call", "Vault := type { private ::f := () -> int { return 1 } }; n := Vault::f()\n", "is private to type" },
    { "constructor", "Vault := type { private ::new := () -> Vault { return {} } }; a := Vault()\n", "is private to type" },
    { "literal field", "Vault := type { private x := 1 }; Vault a = { x = 2 }\n", "is private to type" },
    { "literal access context", "Vault := type { x := 0; private int ::secret = 1 }; Vault a = { x = Vault::secret }\n", "is private to type" },
    { "alias read", "Vault := type { private x := 1 }; Vault a = {}; b := a; n := b.x\n", "is private to type" },
    { "struct field", "Vault := struct { private int x; int y }; a := Vault(); n := a.x\n", "is private to type" },
    { "struct literal", "Vault := struct { private int x; int y }; Vault a = [1, 2]\n", "is private to type" },
    { "private enum", "Vault := type { private Kind := enum { ONE = 1 } }; n := Vault::Kind::ONE\n", "is private to type" },
    { "private nested type", "Vault := type {}; private Vault::Inner := type {}; Vault::Inner b = {}\n", "is private to type" },
    { "private generic member", "Vault := type<T> { private T x = T() }; Vault<int> a = {}; n := a.x\n", "is private to type" },
    { "private generic method", "Vault := type { private f := <T>(T x) -> T { return x } }; Vault a = {}; n := a.f(1)\n", "is private to type" },
    { "overload selected private", "Vault := type { ::f := (float x) -> int { return 1 }; private ::f := (int x) -> int { return 2 } }; n := Vault::f(1)\n", "is private to type" },
    { "private operator", "Vault := type { private ::+ := (Vault x, Vault y) -> int { return 1 } }; Vault a = {}; n := a + a\n", "is private to type" },
    { "private equality", "Vault := type { private ::== := (Vault x, Vault y) -> int { return 1 } }; Vault a = {}; n := a == a\n", "is private to type" },
    { "private local", "f := () { private x := 0 }\n", "private declarations require" },
    { "private global", "private x := 0\n", "private declarations require" },
    { "private anonymous", "a := { private x := 0 }\n", "private members require" },
    { "visibility redeclaration", "Vault := type { private int ::x = 0 }; Vault::x := 2\n", "cannot change visibility" },
    { "static initializer mismatch", "Vault := type { int ::x = \"bad\" }\n", "static initializer" },
    { "private nested independence", "Vault := type { private int ::x = 0 }; Vault::Inner := type { ::f := () -> int { return Vault::x } }\n", "is private to type" },
    { "static reference leak", "Vault := type { private ::f := () -> int { return 1 } }; f := Vault::f\n", "is private to type" },
    { "private indexed receiver", "Vault := type { private x := 1 }; Vault[] a = [{}]; n := a[0].x\n", "is private to type" },
    { "private callback", "Vault := type { private (int) -> int cb = (int x) -> int { return x } }; Vault v = {}; n := v.cb(1)\n", "is private to type" },
    { "private index alias", "Vault := struct int[2] { private x := Vault[0] }; v := Vault(); n := v[0]\n", "is private to type" },
    { "private alias literal", "Vault := struct int[2] { private x := Vault[0] }; Vault v = [1, 2]\n", "is private to type" },
    { "imported private", "use \"tests/lib/private_member_lib.oby\"; ImportedVault v = {}; n := v.value\n", "is private to type" },
    { "generic caller does not grant access", "read := <T>(T v) -> int { return v.x }; Vault := type { private x := 1; ::run := () -> int { Vault v = {}; return read(v) } }; n := Vault::run()\n", "is private to type" },
    { "private indexing operator", "Vault := type { private [] := (int i) -> int { return i } }; Vault v = {}; n := v[0]\n", "is private to type" },
    { "private move", "Vault := type { private Vault ::instance = null }; x := move Vault::instance\n", "is private to type" },
    { "owning static rejects alias", "Node := type { value := 0 }; Node n = {}; Vault := type { Node ::value = $n }\n", "ownership requires" },
    { "private static redeclaration", "Vault := type { private int ::x = 0 }; private Vault::x := 2\n", "is private to type" },
    { "private field redeclaration", "Vault := type { private x := 0 }; private Vault.x := 2\n", "is private to type" },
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
        bool ok = frontend_run(&fe, "private.oby", source);
        bool expected = false;
        for (size_t j = 0; j < array_length(fe.diag.entries); j++) {
            DiagEntry *d = array_get(fe.diag.entries, j);
            if (d->severity == 1 && strstr(d->message, cases[i].expected)) expected = true;
        }
        if (ok || !expected) {
            fprintf(stderr, "FAIL: %s (%s)\n", cases[i].name, ok ? "accepted" : "unexpected diagnostic");
            for (size_t j = 0; j < array_length(fe.diag.entries); j++) {
                DiagEntry *d = array_get(fe.diag.entries, j);
                fprintf(stderr, "  %s\n", d->message);
            }
            failures++;
        }
        frontend_free(&fe);
    }
    if (failures) return 1;
    puts("private diagnostics ok");
    return 0;
}

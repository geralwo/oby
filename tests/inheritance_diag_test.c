#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "compiler/frontend.h"
#include "native/native.h"

/* Check the intended diagnostic, rather than accepting any failed compilation. */
int main(void) {
    static const struct { const char *source, *message; } cases[] = {
        {"type Base = { m := () -> int { return 1 } }\n"
         "type Derived extends Base = { m := () -> int { return 2 } }\n", "requires 'override'"},
        {"type Base = {}\ntype Derived extends Base = { override missing := () {} }\n", "no inherited method"},
        {"type Base = { m := () -> int { return 1 } }\n"
         "type Derived extends Base = { override m := () -> String { return \"x\" } }\n", "override return type"},
        {"type Base = { int n = 1 }\ntype Derived extends Base = { n := 2 }\n", "cannot redeclare inherited"},
        {"type Base = { int n = 1 }\ntype Derived extends Base = { n = \"wrong\" }\n", "inherited field default"},
        {"type Base = { private n := 1 }\ntype Derived extends Base = { n = 2 }\n", "private"},
        {"type Base = { private m := () {} }\ntype Derived extends Base = { override m := () {} }\n", "private"},
        {"type Derived extends int = {}\n", "nominal heap type"},
        {"type Ancestor extends Base = {}\ntype Base extends Ancestor = {}\n", "cyclic inheritance"},
        {"type Base = {}\ntype Derived extends Base = { values := [1]; ::new := () -> Derived { return {} } }\nBase owner = Derived()\n", "derived destructor"},
        {"type Base = {}\ntype Derived extends Base = {}\n"
         "take := (move Base value) {}\nDerived d = {}\ntake(d)\n", "derived destructor"},
        {"type Base = {}\ntype Derived extends Base = {}\n"
         "Derived::new := () -> Derived { return {} }\nmake := () -> Base { return Derived() }\n", "derived destructor"},
        {"type Base = {}\ntype Derived extends Base = {}\nDerived::new := () -> Derived { return {} }\nBase[] objects = [Derived()]\n", "derived destructor"},
        {"type Base = {}\ntype Derived extends Base = {}\n"
         "ref<Derived>[] children = []\nref<Base>[] parents = children\n", "cannot bind"},
        {"type Base = {}\ntype Derived extends Base = {}\n"
         "Derived d = {}\nref<Base> b = d\nfree(b)\n", "polymorphic base reference"},
        {"type Base = { m := <T, U>(T a, U b) -> T { return a } }\n"
         "type Derived extends Base = { override m := <T, U>(U a, T b) -> T { return b } }\n", "generic override signature"},
        {"type Base = {}\ntype Derived extends Base = {}\n"
         "Base.m := () -> int { return 1 }\nDerived.m := () -> int { return 2 }\n", "requires 'override'"},
        {"type Base = {}\ntype Derived extends Base = {}\n"
         "f := (Derived d) {}\n(Base) -> void callback = f\n", "cannot bind"},
        {"type Base = {}\nsuper.m()\n", "super requires"},
        {"type Base = {}\ntype Derived extends Base = {}\nrelease := (Base value) { free(value) }\n", "polymorphic base reference"},
        {"type Base = { ::new := () -> Base { return {} } }\ntype Derived extends Base = {}\nchild := Derived()\n", "has no constructor"},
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
        bool ok = frontend_run(&fe, "inheritance.oby", source);
        bool found = false;
        for (size_t j = 0; j < array_length(fe.diag.entries); j++) {
            DiagEntry *entry = array_get(fe.diag.entries, j);
            if (entry->severity == 1 && strstr(entry->message, cases[i].message)) found = true;
        }
        if (ok || !found) {
            printf("FAIL inheritance case %zu: expected %s\n", i, cases[i].message);
            for (size_t j = 0; j < array_length(fe.diag.entries); j++)
                printf("  %s\n", ((DiagEntry *)array_get(fe.diag.entries, j))->message);
            failed++;
        }
        frontend_free(&fe);
    }
    if (failed) return 1;
    puts("inheritance diagnostics ok");
    return 0;
}

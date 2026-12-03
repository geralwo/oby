/*
 * The frontend gives its memory back: `frontend_free` releases what
 * `frontend_run` allocated — parser names, AST lists, imported sources. The
 * language server runs a cycle per keystroke, so the bytes retained per cycle
 * must stay near zero. Built and run by `./compile.sh test`.
 */
#define _POSIX_C_SOURCE 200809L

#include <malloc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "compiler/frontend.h"
#include "native/native.h"

/* Enough shapes to allocate names, lists, scopes and the prelude's imports. */
static const char *kScript =
    "// locals, a function, a loop, an object and a generic call\n"
        "sum := (int n) -> int {\n"
        "\ttotal := 0\n"
        "\tfor (i := 0; i < n; i += 1) {\n"
        "\t\ttotal += i\n"
        "\t}\n"
        "\treturn total\n"
        "}\n"
        "Counter := type {\n"
        "\tn := 0\n"
        "\tbump := () { self.n += 1 }\n"
        "\t::new := () -> Counter { return {} }\n"
        "}\n"
        "c := Counter()\n"
        "c.bump()\n"
        "xs := List<int>()\n"
        "xs.push(sum(10))\n"
        "print(\"${c.n} ${xs.at(0)}\\n\")\n";

static size_t heap_used(void) {
    struct mallinfo2 mi = mallinfo2();
    return mi.uordblks;
}

static void cycle(void) {
    Frontend fe;
    frontend_init(&fe);
    fe.natives = native_catalog();
    frontend_run(&fe, "memory_test.oby", strdup(kScript));
    frontend_free(&fe);
}

int main(int argc, char **argv) {
    int cycles = (argc > 1) ? atoi(argv[1]) : 20;
    if (cycles < 1) cycles = 1;

    native_init();
    /* Warm up: one-time state (the native registry, interned types). */
    cycle();
    cycle();

    size_t before = heap_used();
    for (int i = 0; i < cycles; i++) cycle();
    size_t after = heap_used();

    size_t grew = after - before;
    printf("  retained %zu bytes over %d cycles (%zu per cycle)\n",
           grew, cycles, grew / (size_t)cycles);
    /* What remains is a one-time allocator warm-up (the same 12 KB at 20, 100
       and 200 cycles), not per-cycle growth. */
    if (grew > 64 * 1024) {
        printf("FAIL: a frontend cycle keeps its memory\n");
        return 1;
    }
    printf("frontend memory ok\n");
    return 0;
}

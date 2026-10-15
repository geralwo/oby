/*
 * The VM gives its memory back: compiling and running a script that owns what
 * it builds — `local` strings, freed with `object::free` — must not grow the
 * heap per cycle. Interpolation is the case that used to leak: it lowered to
 * `to_str`/`str_concat` temporaries no script could name, so a formatting loop
 * grew the heap forever. Built and run by `./compile.sh test`.
 */
#define _POSIX_C_SOURCE 200809L

#include <malloc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "compiler/frontend.h"
#include "compiler/codegen.h"
#include "native/native.h"
#include "vm/vm.h"

/* Every kind of string a script can name and free: an interpolation result, a
   `+` result, and a slice (which touches the `buffer` view). Nothing here is
   left to leak. */
static const char *kScript =
    "run = (int n) -> int {\n"
    "\tlocal total = 0\n"
    "\tfor (local i = 0; i < n; i += 1) {\n"
    "\t\tlocal s = \"v=${i} n=${i}\"\n"
    "\t\tlocal t = s + \"!\"\n"
    "\t\tlocal u = t.trim_start()\n"
    "\t\ttotal += s.length + t.length + u.length\n"
    "\t\tobject::free(s)\n"
    "\t\tobject::free(t)\n"
    "\t\tobject::free(u)\n"
    "\t}\n"
    "\treturn total\n"
    "}\n"
    "total = run(500)\n"
    "total += 1\n";

/* The shapes no script can name: an interpolation result read in place, a
   prelude helper's returned intermediate (`trim`'s slice), and a `+` result
   dropped. The frame pool reclaims all of them at the loop head. */
static const char *kTempScript =
    "run = (int n) -> int {\n"
    "\tlocal total = 0\n"
    "\tlocal s = \"  hello  \"\n"
    "\tfor (local i = 0; i < n; i += 1) {\n"
    "\t\ttotal += \"${i}\".length\n"
    "\t\ttotal += s.trim().length\n"
    "\t\ttotal += (s + \"!\").length\n"
    "\t}\n"
    "\treturn total\n"
    "}\n"
    "total = run(500)\n"
    "total += 1\n";

static size_t heap_used(void) {
    struct mallinfo2 mi = mallinfo2();
    return mi.uordblks;
}

/* Compile and run the script once, the way the CLI does. */
static int run_script(const char *src) {
    Frontend fe;
    frontend_init(&fe);
    if (!frontend_run(&fe, "vm_memory.oby", strdup(src))) {
        frontend_free(&fe);
        return 1;
    }
    CompiledProgram *prog = codegen_run(&fe.sema, &fe.arena);
    VM vm;
    vm_init(&vm, prog->global_size);
    int status = vm_run(&vm, prog->main);
    vm_free(&vm);
    compiled_program_free(prog);
    frontend_free(&fe);
    return status;
}

int main(int argc, char **argv) {
    int cycles = (argc > 1) ? atoi(argv[1]) : 20;
    if (cycles < 1) cycles = 1;

    native_init();
    /* Warm up: one-time state (the native registry, allocator warm-up). */
    if (run_script(kScript) != 0 || run_script(kScript) != 0 ||
        run_script(kTempScript) != 0 || run_script(kTempScript) != 0) {
        printf("FAIL: the script did not run\n");
        return 1;
    }

    size_t before = heap_used();
    for (int i = 0; i < cycles; i++) {
        run_script(kScript);
        run_script(kTempScript);
    }
    size_t after = heap_used();

    size_t grew = after - before;
    printf("  retained %zu bytes over %d cycles (%zu per cycle)\n",
           grew, cycles, grew / (size_t)cycles);
    /* A cycle that frees what it owns retains nothing; what remains is
       allocator warm-up, not per-cycle growth. */
    if (grew > 64 * 1024) {
        printf("FAIL: a compile+run cycle keeps its memory\n");
        return 1;
    }
    printf("vm memory ok\n");
    return 0;
}

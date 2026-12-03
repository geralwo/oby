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
#include "backend/bytecode.h"
#include "native/native.h"
#include "vm/vm.h"

/* Every kind of string a script can name and free: an interpolation result, a
   `+` result, and a slice (which touches the `buffer` view). Nothing here is
   left to leak. */
static const char *kScript =
    "run := (int n) -> int {\n"
        "\ttotal := 0\n"
        "\tfor (i := 0; i < n; i += 1) {\n"
        "\t\ts := \"v=${i} n=${i}\"\n"
        "\t\tt := s + \"!\"\n"
        "\t\tu := t.trim_start()\n"
        "\t\ttotal += s.length + t.length + u.length\n"
        "\t\tfree(s)\n"
        "\t\tfree(t)\n"
        "\t\tfree(u)\n"
        "\t}\n"
        "\treturn total\n"
        "}\n"
        "total := run(500)\n"
        "total += 1\n";

/* The shapes no script can name: an interpolation result read in place, a
   prelude helper's returned intermediate (`trim`'s slice), and a `+` result
   dropped. The frame pool reclaims all of them at the loop head. */
static const char *kTempScript =
    "run := (int n) -> int {\n"
        "\ttotal := 0\n"
        "\ts := \"  hello  \"\n"
        "\tfor (i := 0; i < n; i += 1) {\n"
        "\t\ttotal += \"${i}\".length\n"
        "\t\ttotal += s.trim().length\n"
        "\t\ttotal += (s + \"!\").length\n"
        "\t}\n"
        "\treturn total\n"
        "}\n"
        "total := run(500)\n"
        "total += 1\n";

static size_t heap_used(void) {
    struct mallinfo2 mi = mallinfo2();
    return mi.uordblks;
}

static const char *kInferredOwnershipScript =
    "label := (int i) -> String {\n"
    "    text := \"token=${i}\"\n"
    "    return text\n"
    "}\n"
    "cache := label(0)\n"
    "save := (move String value) { $cache = value }\n"
    "Cell := type { value := 0 }\n"
    "array_of := (int i) -> int[] { return [i] }\n"
    "cell_of := (int i) -> Cell { return { value = i } }\n"
    "closure_of := (int i) -> () -> int { return () -> int { return i } }\n"
    "reader_of := (int i) -> () -> int {\n"
    "    text := label(i)\n"
    "    read := () [move text] -> int { return text.length }\n"
    "    return read\n"
    "}\n"
    "Token := type { lexeme := \"\" }\n"
    "tokens_of := (int i) -> Token[] {\n"
    "    Token[] tokens = []\n"
    "    tokens.push({ lexeme = label(i) })\n"
    "    tokens.push({ lexeme = label(i) })\n"
    "    return tokens\n"
    "}\n"
    "run := () -> int {\n"
    "    total := 0\n"
    "    for (i := 0; i < 1000; i += 1) {\n"
    "        text := label(i)\n"
    "        alias := text\n"
    "        bytes := alias.buffer\n"
    "        total += bytes.length\n"
    "        next := text\n"
    "        total += next.length\n"
    "        save(label(i))\n"
    "        total += $cache.length - next.length\n"
    "        items := array_of(i)\n"
    "        cell := cell_of(i)\n"
    "        callback := closure_of(i)\n"
    "        total += items[0] + cell.value + callback() - 3 * i\n"
    "        read := reader_of(i)\n"
    "        total += read() - next.length\n"
    "        sliced := next.slice(0, next.length)\n"
    "        total += sliced.length - next.length\n"
    "        entries := [{ key := label(i); tags := [label(i), label(i)] }]\n"
    "        entries.push({ key := label(i); tags := [label(i)] })\n"
    "        borrowed := entries[0].tags[1]\n"
    "        total += borrowed.length - next.length\n"
    "        releasable := [\"token=${i}\", \"token=${i}\"]\n"
    "        original := releasable[0]\n"
    "        total += original.length - next.length\n"
    "        releasable[0] = \"token=${i}\"\n"
    "        taken := releasable.remove(0)\n"
    "        last := taken\n"
    "        total += last.length - next.length\n"
    "        releasable.pop()\n"
    "        tokens := tokens_of(i)\n"
    "        taken_token := tokens.pop()\n"
    "        lexeme := taken_token.lexeme\n"
    "        total += lexeme.length - next.length\n"
    "        if i % 2 == 0 { continue }\n"
    "    }\n"
    "    return total\n"
    "}\n"
    "assert(run() == 17780)\n";

/* Compile and run the script once, the way the CLI does. */
static int run_script_with_arena_usage(const char *src, size_t *arena_used) {
    Frontend fe;
    frontend_init(&fe);
    fe.natives = native_catalog();
    if (!frontend_run(&fe, "vm_memory.oby", strdup(src))) {
        frontend_free(&fe);
        return 1;
    }
    BytecodeProgram *prog = bytecode_generate(&fe.sema, &fe.arena);
    VM vm;
    vm_init(&vm, prog->global_size, native_host());
    int status = vm_run(&vm, prog->main);
    if (arena_used) {
        *arena_used = 0;
        for (ArenaChunk *chunk = vm.arena.head; chunk; chunk = chunk->next)
            *arena_used += chunk->used;
    }
    vm_free(&vm);
    bytecode_program_free(prog);
    frontend_free(&fe);
    return status;
}

static int run_script(const char *src) {
    return run_script_with_arena_usage(src, NULL);
}

/* Straight-line statements have no loop checkpoint. At HALT they should
   retain far less arena storage than the sum of their temporary strings. */
static bool statement_temps_are_bounded(void) {
    static const char init[] = "total := 0\n";
    static const char stmt[] = "total += \"temporary-${12345}\".length\n";
    const size_t count = 1024;
    char *src = malloc(sizeof init + count * (sizeof stmt - 1));
    if (!src) return false;
    char *out = src;
    memcpy(out, init, sizeof init - 1);
    out += sizeof init - 1;
    for (size_t i = 0; i < count; i++, out += sizeof stmt - 1)
        memcpy(out, stmt, sizeof stmt - 1);
    *out = '\0';
    size_t used = 0;
    int status = run_script_with_arena_usage(src, &used);
    free(src);
    if (status == 0 && used <= 32 * 1024) return true;
    printf("FAIL: scalar statements retained %zu arena bytes (status %d)\n", used, status);
    return false;
}

int main(int argc, char **argv) {
    int cycles = (argc > 1) ? atoi(argv[1]) : 20;
    if (cycles < 1) cycles = 1;

    native_init();
    if (!statement_temps_are_bounded()) return 1;
    /* Warm up: one-time state (the native registry, allocator warm-up). */
    if (run_script(kScript) != 0 || run_script(kScript) != 0 ||
        run_script(kTempScript) != 0 || run_script(kTempScript) != 0 ||
        run_script(kInferredOwnershipScript) != 0) {
        printf("FAIL: the script did not run\n");
        return 1;
    }

    size_t before = heap_used();
    for (int i = 0; i < cycles; i++) {
        run_script(kScript);
        run_script(kTempScript);
        if (run_script(kInferredOwnershipScript) != 0) return 1;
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

/*
 * The disassembler's listing is a golden: it is what makes a codegen change
 * reviewable, so its format is pinned here. The script is compiled with the
 * prelude (as every script is) and only the functions the script itself
 * defines are listed — the prelude's would churn the golden on every prelude
 * edit, and their global slot numbers would too.
 *
 * On a mismatch the actual listing is printed, so the golden can be updated by
 * hand after reviewing the change.
 *
 * Built and run by `./compile.sh test`. Phase 1 of `plans/vm_optimization.md`.
 */
#define _POSIX_C_SOURCE 200809L

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "compiler/frontend.h"
#include "backend/bytecode.h"
#include "native/native.h"
#include "bytecode/disasm.h"
#include "util.h"

static const char *const SCRIPT = "tests/disasm/loop.oby";
static const char *const GOLDEN = "tests/disasm/loop.out";

/* The functions the script defines, in the order the golden lists them. */
static const char *const FUNCTIONS[] = { "probe_loop", "probe_nested" };
#define FUNCTION_COUNT (sizeof FUNCTIONS / sizeof FUNCTIONS[0])

/* The last function named `name`: the script's own are compiled after the
   prelude's, so a name the prelude also uses resolves to the script's. */
static Function *find_function(BytecodeProgram *prog, const char *name) {
    Function *found = NULL;
    for (size_t i = 0; i < array_length(prog->functions); i++) {
        Function *fn = *(Function **)array_get(prog->functions, i);
        if (fn->name && strcmp(fn->name, name) == 0) found = fn;
    }
    return found;
}

/* The listing of the script's functions, through a temp file (the
   disassembler writes to a `FILE *`, and `open_memstream` is not portable). */
static char *listing(BytecodeProgram *prog) {
    FILE *f = tmpfile();
    if (!f) return NULL;
    for (size_t i = 0; i < FUNCTION_COUNT; i++) {
        Function *fn = find_function(prog, FUNCTIONS[i]);
        if (!fn) { fclose(f); return NULL; }
        disasm_function(f, fn);
    }
    fflush(f);
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *buf = (char *)malloc((size_t)n + 1);
    if (!buf || fread(buf, 1, (size_t)n, f) != (size_t)n) {
        free(buf);
        fclose(f);
        return NULL;
    }
    buf[n] = '\0';
    fclose(f);
    return buf;
}

/* CRLF and LF compare equal: the repository lives on Windows and either side
   can be rewritten by an editor. */
static void to_lf(char *s) {
    char *w = s;
    for (char *r = s; *r; r++) {
        if (*r == '\r' && r[1] == '\n') continue;
        *w++ = *r;
    }
    *w = '\0';
}

int main(void) {
    char *source = read_file(SCRIPT);
    if (!source) {
        printf("FAIL: cannot read %s\n", SCRIPT);
        return 1;
    }

    native_init();
    Frontend fe;
    frontend_init(&fe);
    fe.natives = native_catalog();
    if (!frontend_run(&fe, SCRIPT, source)) {
        printf("FAIL: %s does not compile\n", SCRIPT);
        frontend_free(&fe);
        return 1;
    }
    BytecodeProgram *prog = bytecode_generate(&fe.sema, &fe.arena);

    char *actual = listing(prog);
    if (!actual) {
        printf("FAIL: %s does not define every expected function\n", SCRIPT);
        bytecode_program_free(prog);
        frontend_free(&fe);
        return 1;
    }

    char *want = read_file(GOLDEN);
    if (!want) {
        printf("FAIL: cannot read %s\n", GOLDEN);
        free(actual);
        bytecode_program_free(prog);
        frontend_free(&fe);
        return 1;
    }
    to_lf(actual);
    to_lf(want);

    int status = 0;
    if (strcmp(actual, want) != 0) {
        printf("FAIL: the listing changed\n--- actual ---\n%s--- golden ---\n%s",
               actual, want);
        status = 1;
    } else {
        printf("disasm ok (%zu functions)\n", (size_t)FUNCTION_COUNT);
    }

    free(want);
    free(actual);
    bytecode_program_free(prog);
    frontend_free(&fe);
    return status;
}

/*
 * Allocation probe (not part of the suite): compile and run one script with
 * the runtime's allocation counters (-DOBY_ALLOC_STATS) and the linker's
 * --wrap around malloc/calloc/realloc/free, and print both per pipeline
 * phase. `vm_run` is the script's own allocations; the rest is compile-time.
 *
 *   ./compile.sh alloc-probe
 *   ./build/alloc_probe script.oby
 *
 * Each row is a delta for its phase; `live` is cumulative. The counters are
 * documented in include/core/alloc_stats.h.
 */
#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "compiler/frontend.h"
#include "backend/bytecode.h"
#include "core/alloc_stats.h"
#include "core/os.h"
#include "native/native.h"
#include "vm/vm.h"

static size_t g_malloc, g_calloc, g_realloc, g_free;

void *__real_malloc(size_t);
void *__real_calloc(size_t, size_t);
void *__real_realloc(void *, size_t);
void __real_free(void *);

void *__wrap_malloc(size_t n) { g_malloc++; return __real_malloc(n); }
void *__wrap_calloc(size_t a, size_t b) { g_calloc++; return __real_calloc(a, b); }
void *__wrap_realloc(void *p, size_t n) { g_realloc++; return __real_realloc(p, n); }
void __wrap_free(void *p) { if (p) g_free++; __real_free(p); }

static size_t m0, c0, r0, f0;
static AllocStats a0;

/* Open a measurement window: zero the counters and the snapshot together, so
   the next phase's row is a delta from here. */
static void stats_reset(void) {
    alloc_stats_reset();
    a0 = oby_alloc_stats;
}

static void phase(const char *label) {
    size_t m = g_malloc, c = g_calloc, r = g_realloc, f = g_free;
    AllocStats a = oby_alloc_stats;

    fprintf(stderr, "%s\n", label);
    fprintf(stderr, "  malloc %6zu  calloc %5zu  realloc %5zu  free %6zu  live %7zu\n",
            m - m0, c - c0, r - r0, f - f0, (m + c + r) - f);
    fprintf(stderr, "  string %6zu  array %6zu  array_buf %6zu  object %6zu"
                    "  closure %6zu  natives %6zu\n",
            a.count[ALLOC_STRING] - a0.count[ALLOC_STRING],
            a.count[ALLOC_ARRAY] - a0.count[ALLOC_ARRAY],
            a.count[ALLOC_ARRAY_BUF] - a0.count[ALLOC_ARRAY_BUF],
            a.count[ALLOC_OBJECT] - a0.count[ALLOC_OBJECT],
            a.count[ALLOC_CLOSURE] - a0.count[ALLOC_CLOSURE],
            a.natives - a0.natives);

    m0 = m; c0 = c; r0 = r; f0 = f;
    a0 = a;
}

int main(int argc, char **argv) {
    setvbuf(stderr, NULL, _IONBF, 0);

    const char *path = argc > 1 ? argv[1] : "script.oby";
    FILE *fp = fopen(path, "rb");
    if (!fp) { perror(path); return 1; }
    fseek(fp, 0, SEEK_END);
    long len = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    char *src = (char *)malloc((size_t)len + 1);
    if (!src || fread(src, 1, (size_t)len, fp) != (size_t)len) return 1;
    src[len] = '\0';
    fclose(fp);

    os_args_init(argc, argv);
    native_init();
    native_register_std();

    m0 = g_malloc; c0 = g_calloc; r0 = g_realloc; f0 = g_free;
    stats_reset();

    Frontend fe;
    frontend_init(&fe);
    fe.natives = native_catalog();
    if (!frontend_run(&fe, path, src)) { diag_summary(&fe.diag); return 1; }
    phase("frontend");

    BytecodeProgram *prog = bytecode_generate(&fe.sema, &fe.arena);
    phase("codegen");

    VM vm;
    vm_init(&vm, prog->global_size, native_host());
    phase("vm_init");

    stats_reset();
    int status = vm_run(&vm, prog->main);
    phase("vm_run");

    vm_free(&vm);
    bytecode_program_free(prog);
    frontend_free(&fe);
    phase("teardown");

    fprintf(stderr, "status=%d\n", status);
    return 0;
}

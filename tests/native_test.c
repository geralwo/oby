/*
 * Standalone test for the native registry. Built and run by `./compile.sh test`
 * (every C file under tests/ becomes its own binary and must exit 0).
 */
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include "native/native.h"

static int failures = 0;

static void check(const char *what, long long got, long long want) {
    if (got != want) {
        printf("  FAIL %s: got %lld, want %lld\n", what, got, want);
        failures++;
    } else {
        printf("  ok   %s = %lld\n", what, got);
    }
}

/* A native takes the C-layout argument block and writes its result at the
   base, so the test builds the same struct the compiler would. */
typedef struct { int32_t a, b; } add_args;

static void dummy_add(void *args, void *result) {
    add_args *in = args;
    *(int32_t *)result = in->a + in->b;
}

int main(void) {
    native_init();

    check("native_add", native_add("dummy_add", dummy_add, "(int, int) -> int") ? 1 : 0, 1);
    int id = native_find("dummy_add");
    check("native_find(\"dummy_add\")", id, 0);
    check("native_find(\"missing\")", native_find("missing"), -1);
    check("native_add rejects a duplicate", native_add("dummy_add", dummy_add, "(int, int) -> int") ? 0 : 1, 1);
    check("native_sig", strcmp(native_sig(id), "(int, int) -> int") == 0 ? 1 : 0, 1);

    add_args args = { 1, 41 };
    int32_t r = 0;
    native_call(id, &args, &r);
    check("native_call(dummy_add, 1, 41)", r, 42);

    const char *name = native_name(id);
    if (!name || strcmp(name, "dummy_add") != 0) {
        printf("  FAIL native_name\n");
        failures++;
    } else {
        printf("  ok   native_name = %s\n", name);
    }

    if (failures) {
        printf("%d failure(s)\n", failures);
        return 1;
    }
    printf("all ok\n");
    return 0;
}

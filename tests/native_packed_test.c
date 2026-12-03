/*
 * A packed aggregate crosses the native boundary as its raw bytes: the compiler
 * lays the argument block out the way a C struct would be, so a native can take
 * a `vec3i` (12 bytes, align 4) and return one. Built and run by
 * `./compile.sh test`.
 */
#define _POSIX_C_SOURCE 200809L

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "compiler/frontend.h"
#include "backend/bytecode.h"
#include "native/native.h"
#include "vm/vm.h"

/* The C view of `vec3i = packed int[3]`. */
typedef struct { int32_t x, y, z; } vec3i_c;

typedef struct { vec3i_c v; } sum3_args;
typedef struct { int32_t a, b, c; } make3_args;

static void nat_sum3(void *args, void *result) {
    sum3_args *in = args;
    *(int32_t *)result = in->v.x + in->v.y + in->v.z;
}

static void nat_make3(void *args, void *result) {
    make3_args *in = args;
    vec3i_c *out = result;
    out->x = in->a;
    out->y = in->b;
    out->z = in->c;
}

static const char *kScript =
    "sum3 := extern test_sum3(vec3i v) -> int\n"
        "make3 := extern test_make3(int a, int b, int c) -> vec3i\n"
        "v := vec3i(1, 2, 3)\n"
        "print(int::to_str(sum3(v)))\n"
        "w := make3(4, 5, 6)\n"
        "print(int::to_str(w.x * 100 + w.y * 10 + w.z))\n";

int main(void) {
    native_init();
    if (!native_add("test_sum3", nat_sum3, "(vec3i) -> int") ||
        !native_add("test_make3", nat_make3, "(int, int, int) -> vec3i")) {
        printf("FAIL: the natives did not register\n");
        return 1;
    }

    Frontend fe;
    frontend_init(&fe);
    fe.natives = native_catalog();
    if (!frontend_run(&fe, "native_packed.oby", strdup(kScript))) {
        diag_summary(&fe.diag);
        frontend_free(&fe);
        return 1;
    }
    BytecodeProgram *prog = bytecode_generate(&fe.sema, &fe.arena);
    VM vm;
    vm_init(&vm, prog->global_size, native_host());
    int status = vm_run(&vm, prog->main);
    vm_free(&vm);
    bytecode_program_free(prog);
    frontend_free(&fe);

    if (status != 0) {
        printf("FAIL: the script did not run\n");
        return 1;
    }
    printf("struct native ok\n");
    return 0;
}

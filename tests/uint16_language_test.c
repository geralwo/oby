#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "backend/bytecode.h"
#include "bytecode/image.h"
#include "compiler/frontend.h"
#include "interface/native_abi.h"
#include "native/native.h"
#include "util.h"
#include "vm/vm.h"

static void rejects(const char *source, const char *reason) {
    Frontend f;
    frontend_init(&f); f.natives = native_catalog(); diag_set_capture(&f.diag, true);
    bool ok = frontend_run(&f, "uint16-invalid.oby", strdup(source));
    bool found = false;
    for (size_t i = 0; i < array_length(f.diag.entries); i++)
        if (strstr(((DiagEntry *)array_get(f.diag.entries, i))->message, reason)) found = true;
    if (ok || !found) {
        fprintf(stderr, "expected %s in %s\n", reason, source);
        for (size_t i = 0; i < array_length(f.diag.entries); i++) fprintf(stderr, "%s\n", ((DiagEntry *)array_get(f.diag.entries, i))->message);
        abort();
    }
    frontend_free(&f);
}
static void execute(const char *source, const char *expected_error) {
    Frontend f;
    frontend_init(&f); f.natives = native_catalog();
    assert(frontend_run(&f, "uint16-runtime.oby", strdup(source)));
    BytecodeProgram *program = bytecode_generate(&f.sema, &f.arena);
    assert(program);
    Type *type = f.sema.types.uint16_type;
    assert(type_size(type) == sizeof(unsigned short) && type_align(type) == _Alignof(unsigned short));
    assert(type_is_unsigned(type) && type != f.sema.types.byte && type != f.sema.types.uint_type);
    NativeAbiType description = {NATIVE_ABI_UNSIGNED, 2, 2, NULL, 0, NULL};
    NativeAbiFunction signature = {0, NULL, &description};
    Type *function = type_func(&f.sema.types, NULL, 0, type);
    assert(type_native_abi_hash(&f.arena, function) == native_abi_hash(&signature));
    size_t size;
    unsigned char *bytes = image_write(program->functions->buffer, program->functions->length, 0, program->global_size, &size);
    Image image;
    assert(bytes && image_load(bytes, size, &image));
    free(bytes); frontend_free(&f); bytecode_program_free(program);
    VM vm;
    vm_init(&vm, image.global_size, native_host());
    int status = vm_run(&vm, image.entry);
    if (expected_error) assert(status && strstr(vm_last_error(&vm)->message, expected_error));
    else assert(!status);
    image_free(&image);
    assert(vm_close(&vm));
}
int main(void) {
    rejects("uint16 value = 65536", "does not fit 'uint16'");
    rejects("uint16 value = -1", "does not fit 'uint16'");
    rejects("run := () { number := 1; uint16 value = number }", "cannot bind");
    rejects("run := () { uint16 value = 1; byte small = value }", "cannot bind");
    rejects("value := uint16(1.5)", "cannot convert");
    rejects("run := () { uint16 value = 1; result := -value }", "cannot negate an unsigned");
    rejects("value := uint16(1) << 16", "shift count");
    rejects("run := () { uint16[] values = [1]; int[] other = values }", "cannot bind");
    rejects("run := () { byte[] values = [1]; uint16[] other = values }", "cannot bind");
    rejects("type Worker = (int) -> int\nwork := (uint16 x) -> int { return x }\nWorker operation = work", "cannot bind");
    rejects("type Worker = () -> int\nwork := () -> uint16 { return 1 }\nWorker operation = work", "cannot bind");
    char *source = read_file("tests/uint16_test.oby");
    assert(source); execute(source, NULL); free(source);
    execute("run := () { uint16 value = 1; shift := 16; result := value << shift }\nrun()", "shift count out of range");
    execute("run := () { uint16 zero = 0; result := uint16(42) / zero }\nrun()", "division by zero");
    puts("uint16 range, conversion and ABI checks preserve two-byte arrays, fields and Thread handoffs");
    return 0;
}

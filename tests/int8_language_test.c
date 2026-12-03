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
    bool ok = frontend_run(&f, "int8-invalid.oby", strdup(source));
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
    assert(frontend_run(&f, "int8-runtime.oby", strdup(source)));
    BytecodeProgram *program = bytecode_generate(&f.sema, &f.arena);
    assert(program);
    Type *type = f.sema.types.int8_type;
    assert(type_size(type) == sizeof(signed char) && type_align(type) == _Alignof(signed char));
    assert(!type_is_unsigned(type) && type != f.sema.types.byte && type != f.sema.types.uint_type);
    NativeAbiType description = {NATIVE_ABI_SIGNED, 1, 1, NULL, 0, NULL};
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
    rejects("int8 value = 128", "does not fit 'int8'");
    rejects("int8 value = -129", "does not fit 'int8'");
    rejects("run := () { number := 1; int8 value = number }", "cannot bind");
    rejects("run := () { byte number = 1; int8 value = number }", "cannot bind");
    rejects("run := () { int8 value = 1; byte number = value }", "cannot bind");
    rejects("value := int8(1.5)", "cannot convert");
    rejects("value := int8(1) << 8", "shift count");
    rejects("run := () { int8[] values = [1]; int[] other = values }", "cannot bind");
    rejects("run := () { byte[] values = [1]; int8[] other = values }", "cannot bind");
    rejects("type Worker = (int) -> int\nwork := (int8 x) -> int { return x }\nWorker operation = work", "cannot bind");
    rejects("type Worker = () -> byte\nwork := () -> int8 { return 1 }\nWorker operation = work", "cannot bind");
    char *source = read_file("tests/int8_test.oby");
    assert(source); execute(source, NULL); free(source);
    execute("run := () { int8 value = 1; shift := 8; result := value << shift }\nrun()", "shift count out of range");
    execute("run := () { int8 zero = 0; result := int8(42) / zero }\nrun()", "division by zero");
    puts("int8 range, conversion and ABI checks preserve one-byte arrays, fields and Thread handoffs");
    return 0;
}

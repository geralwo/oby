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
    bool ok = frontend_run(&f, "c-callback-invalid.oby", strdup(source));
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
    assert(frontend_run(&f, "c-callback-runtime.oby", strdup(source)));
    BytecodeProgram *program = bytecode_generate(&f.sema, &f.arena);
    assert(program);
    Type *signature = type_func(&f.sema.types, NULL, 0, f.sema.types.int_type);
    Type *pointer = type_cfunc(&f.sema.types, signature);
    assert(type_size(pointer) == sizeof(void *) && type_align(pointer) == _Alignof(void *));
    assert(!type_is_tagged(pointer) && !type_owns_value(pointer));
    Type *other_signature = type_func(&f.sema.types, NULL, 0, f.sema.types.byte);
    Type *other_pointer = type_cfunc(&f.sema.types, other_signature);
    Type *parameters[] = {pointer}, *other_parameters[] = {other_pointer};
    Type *first = type_func(&f.sema.types, parameters, 1, f.sema.types.void_type);
    Type *second = type_func(&f.sema.types, other_parameters, 1, f.sema.types.void_type);
    assert(type_native_abi_hash(&f.arena, first) && type_native_abi_hash(&f.arena, first) != type_native_abi_hash(&f.arena, second));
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
    rejects("type Bad = cfunc<int>", "C-compatible");
    rejects("type Fn = (String) -> int\ntype Bad = cfunc<Fn>", "C-compatible");
    rejects("type Fn = (void) -> int\ntype Bad = cfunc<Fn>", "C-compatible");
    rejects("type Fn = (int) -> int\noperation := (int value) -> int { return value }\ncfunc<Fn> pointer = operation", "cannot bind");
    rejects("type Fn = (int) -> int\ncfunc<Fn> pointer = null\nFn operation = pointer", "cannot bind");
    rejects("type Fn = (int) -> int\ntype Other = (byte) -> int\ncfunc<Fn> pointer = null\ncfunc<Other> other = pointer", "cannot bind");
    rejects("type Fn = (int) -> int\nCallback<Fn> callback = {}", "only be created");
    rejects("type Fn = (int) -> int\ntype Fake extends Callback<Fn> = {}", "cannot inherit");
    rejects("type Fn = (int) -> int\n__callback_pointer(null)", "private to the prelude");
    rejects("type Fn = (int) -> int\nrun := () { values := [1]; operation := (int value) -> int { return values[0] + value }; callback := Callback<Fn>(move operation) }", "unproven construction");
    rejects("type Fn = (int) -> int\nrun := () { values := [1]; alias := values; operation := (int value) [move values] -> int { return values[0] + value }; callback := Callback<Fn>(move operation) }", "live scoped alias");
    char *source = read_file("tests/c_callback_test.oby");
    assert(source); execute(source, NULL); free(source);
    execute("type Fn = (int) -> int\nrun := () { cfunc<Fn> pointer = null; pointer(1) }\nrun()", "null C function pointer");
    execute("type Fn = (int) -> int\nbad := (int value) -> int { panic(\"callback failed\"); return 0 }\nrun := () { callback := Callback<Fn>(bad); callback.pointer()(1) }\nrun()", "callback failed");
    execute("type Fn = (int) -> int\nCallback<Fn> active_callback = null\ndestroy_self := (int value) -> int { free($active_callback); return value }\nrun := () { $active_callback = Callback<Fn>(destroy_self); $active_callback.pointer()(42) }\nrun()", "cannot destroy a callback");
    execute("type Fn = (int) -> int\nCallback<Fn> active_callback = null\ndestroy_self := (int value) -> int { free($active_callback); return value }\nnested := (int value) -> int { callback := Callback<Fn>(destroy_self); return callback.pointer()(value) }\nrun := () { $active_callback = Callback<Fn>(nested); $active_callback.pointer()(42) }\nrun()", "cannot destroy a callback");
    puts("C callback types, ownership, captures, ABI identity and images preserve synchronous entry");
    return 0;
}

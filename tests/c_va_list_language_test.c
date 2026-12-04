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
    bool ok = frontend_run(&f, "cva-invalid.oby", strdup(source));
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
    assert(frontend_run(&f, "cva-runtime.oby", strdup(source)));
    BytecodeProgram *program = bytecode_generate(&f.sema, &f.arena);
    assert(program);
    Type *type = f.sema.types.c_va_list;
    assert(type_size(type) == sizeof(void *) && type_align(type) == _Alignof(void *));
    assert(!type_is_tagged(type) && !type_owns_value(type));
    NativeAbiType borrowed = {NATIVE_ABI_CVALIST, sizeof(void *), _Alignof(void *), NULL, 0, NULL};
    NativeAbiType nothing = {NATIVE_ABI_VOID, 0, 1, NULL, 0, NULL};
    const NativeAbiType *parameters[] = {&borrowed};
    NativeAbiFunction abi = {1, parameters, &nothing};
    Type *inputs[] = {type};
    Type *signature = type_func(&f.sema.types, inputs, 1, f.sema.types.void_type);
    assert(type_native_abi_hash(&f.arena, signature) == native_abi_hash(&abi));
    abi.result = &borrowed; assert(!native_abi_hash(&abi));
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
    rejects("type Bad = () -> CVaList", "CVaList is a scoped borrow");
    rejects("type Bad = ref<CVaList>", "CVaList is a scoped borrow");
    rejects("CVaList[] values = []", "CVaList is a scoped borrow");
    rejects("Bad := struct { CVaList value }", "inline value type");
    rejects("Bad := type { CVaList value = null }", "cannot");
    rejects("CVaList value = null", "cannot bind");
    rejects("run := () { value := CVaList() }", "constructor");
    rejects("run := (CVaList args) -> CVaList { return args }", "CVaList");
    rejects("run := (CVaList args) { closure := () { copy := args } }", "CVaList cannot escape");
    rejects("type Consumer = (CVaList) -> void\nrun := (Consumer unknown, CVaList args) { unknown(args) }", "CVaList cannot escape");
    rejects("run := (CVaList args) { consume := (CVaList value) {}; worker := Thread::spawn(args, consume) }", "borrowed");
    rejects("__cvarargs_format(null, null)", "private to the prelude");
    execute("copy := (ref<byte> format, CVaList args) -> String { alias := args; return CVarArgs::format(format, alias) }", NULL);
    execute("type LogFn = (int, ref<byte>, CVaList) -> void\nformat_log := (int level, ref<byte> format, CVaList args) { message := CVarArgs::format(format,args) }\nrun := () { callback := Callback<LogFn>(format_log); assert(callback.error() == \"\") }\nrun()", NULL);
    puts("CVaList ABI and scoped helper checks reject escapes, storage, captures and thread transfer");
    return 0;
}

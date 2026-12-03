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

static void rejects(const char *source) {
    Frontend f;
    frontend_init(&f); f.natives = native_catalog(); diag_set_capture(&f.diag, true);
    assert(!frontend_run(&f, "bool-invalid.oby", strdup(source)));
    frontend_free(&f);
}
int main(void) {
    rejects("run := () { values := [true, false]; int[] numbers = values }");
    rejects("run := () { values := [1, 2]; bool[] flags = values }");
    rejects("type Numeric = () -> int\nactual := () -> bool { return true }\nNumeric f = actual");
    rejects("type Test = (bool) -> bool\nactual := (int n) -> bool { return n > 0 }\nTest f = actual");
    Frontend f;
    frontend_init(&f); f.natives = native_catalog();
    assert(frontend_run(&f, "bool-types.oby", strdup(
        "literal := true\ncomparison := 1 < 2\nlogical := 2 and 3\ninverted := not 1\n"
        "check := (bool value = true) -> bool { return value }\nassert(check())\n"
        "assert(not check(false))\n")));
    Type *boolean = f.sema.types.bool_type;
    assert(boolean != f.sema.types.byte && boolean->is_bool && type_size(boolean) == sizeof(_Bool));
    assert(type_align(boolean) == _Alignof(_Bool));
    const char *names[] = {"literal", "comparison", "logical", "inverted"};
    for (size_t i = 0; i < sizeof names / sizeof *names; i++)
        assert(scope_lookup_local(f.sema.global, names[i])->type == boolean);
    Type *bool_fn = type_func(&f.sema.types, NULL, 0, boolean);
    Type *byte_fn = type_func(&f.sema.types, NULL, 0, f.sema.types.byte);
    uint64_t bool_hash = type_native_abi_hash(&f.arena, bool_fn);
    assert(bool_hash && bool_hash != type_native_abi_hash(&f.arena, byte_fn));
    NativeAbiType description = {NATIVE_ABI_BOOL, sizeof(_Bool), _Alignof(_Bool), NULL, 0, NULL};
    NativeAbiFunction signature = {0, NULL, &description};
    assert(native_abi_hash(&signature) == bool_hash);
    description.size = 4;
    assert(!native_abi_hash(&signature));
    frontend_free(&f);

    frontend_init(&f); f.natives = native_catalog();
    assert(frontend_run(&f, "tests/bool_test.oby", read_file("tests/bool_test.oby")));
    BytecodeProgram *program = bytecode_generate(&f.sema, &f.arena);
    assert(program);
    size_t size;
    unsigned char *bytes = image_write(program->functions->buffer, program->functions->length, 0, program->global_size, &size);
    Image image;
    assert(bytes && image_load(bytes, size, &image));
    free(bytes); frontend_free(&f); bytecode_program_free(program);
    VM vm;
    vm_init(&vm, image.global_size, native_host());
    assert(!vm_run(&vm, image.entry));
    image_free(&image);
    assert(vm_close(&vm));
    puts("bool types, C ABI identity and owned artifacts preserve scalar, aggregate and Thread results");
    return 0;
}

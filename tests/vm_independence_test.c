#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "bytecode/image.h"
#include "vm/vm.h"
static int result_value;
static void record(void *args, void *result) { (void)result; memcpy(&result_value, args, sizeof result_value); }
static NativeFn resolve_function(void *context, const NativeDecl *declaration) {
    (void)context;
    return !strcmp(declaration->name, "record") ? record : NULL;
}
static const char *invoke(const NativeBinding *binding, void *args, void *result) {
    void *context = binding->context;
    NativeFn fn = binding->function;
    (void)context; fn(args, result); return NULL;
}
static NativeBinding resolve(void *context, const NativeDecl *declaration) {
    NativeFn function = resolve_function(context, declaration);
    return function ? (NativeBinding){context, function, invoke} : (NativeBinding){0};
}
int main(void) {
    NativeDecl declaration = {"record", "(int) -> void", false, false, 0};
    NativeImports imports = {&declaration, 1, NULL, 0};
    Function *entry = function_new("standalone bytecode");
    if (!entry) return 1;
    entry->imports = &imports;
    entry->frame_size = 8;
    function_add_const(entry, const_int(42));
    function_emit(entry, INSTR_ABXN(OP_LOADK, 0, 0, KIND_INT32));
    function_emit(entry, INSTR_ABCN(OP_CALLNATIVE, 0, 0, 4, 0));
    function_emit(entry, INSTR_ABC(OP_HALT, 0, 0, 0));
    size_t length;
    unsigned char *bytes = image_write(&entry, 1, 0, 0, &length);
    function_free(entry); ob_free((Obj *)entry);
    NativeHost host = {NULL, resolve};
    if (!bytes || image_run(bytes, length, &host) || result_value != 42) return 1;
    free(bytes);
    puts("VM runs an artifact without compiler, prelude or built-in native implementations");
    return 0;
}

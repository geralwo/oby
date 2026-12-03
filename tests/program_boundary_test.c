#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "compiler/frontend.h"
#include "backend/bytecode.h"
#include "bytecode/image.h"
#include "vm/vm.h"
static int observed;
static void record(void *args, void *result) { (void)result; memcpy(&observed, args, sizeof observed); }
static NativeFn resolve_function(void *ctx, const NativeDecl *decl) {
    (void)ctx;
    return !strcmp(decl->name, "boundary_record") && !strcmp(decl->signature, "(int) -> void") ? record : NULL;
}
static const char *invoke(const NativeBinding *binding, void *args, void *result) {
    void *ctx = binding->context;
    NativeFn fn = binding->function;
    (void)ctx; fn(args, result); return NULL;
}
static const char *empty_prelude(void *ctx, const char *path) { (void)ctx; (void)path; return ""; }
static NativeBinding resolve(void *context, const NativeDecl *declaration) {
    NativeFn function = resolve_function(context, declaration);
    return function ? (NativeBinding){context, function, invoke} : (NativeBinding){0};
}
int main(void) {
    const char *text = "record := extern boundary_record(int value) -> void\nanswer := () -> int { return 42 }\nrecord(answer())\n";
    char *source = malloc(strlen(text) + 1);
    if (!source) return 1;
    strcpy(source, text);
    char *name = malloc(32), *signature = malloc(32);
    if (!name || !signature) return 1;
    strcpy(name, "boundary_record"); strcpy(signature, "(int) -> void");
    NativeDecl declaration = {name, signature, false, false, 0};
    Frontend frontend;
    frontend_init(&frontend);
    frontend.natives = (NativeCatalog){&declaration, 1};
    frontend.read_source = empty_prelude;
    if (!frontend_run(&frontend, "boundary.oby", source)) return 1;
    BytecodeProgram *program = bytecode_generate(&frontend.sema, &frontend.arena);
    frontend_free(&frontend); free(name); free(signature);
    if (!program) return 1;
    NativeHost host = {NULL, resolve};
    VM vm;
    vm_init(&vm, program->global_size, &host);
    if (vm_run(&vm, program->main) || observed != 42) return 1;
    vm_free(&vm);
    size_t size;
    unsigned char *bytes = image_write((Function **)array_data(program->functions),
        array_length(program->functions), 0, program->global_size, &size);
    bytecode_program_free(program);
    if (!bytes) return 1;
    observed = 0;
    if (image_run(bytes, size, &host) || observed != 42) return 1;
    NativeHost missing = {0};
    if (image_run(bytes, size, &missing) == 0) return 1;
    free(bytes);
    puts("program outlives compiler, source and native declarations; runtime binds imports explicitly");
    return 0;
}

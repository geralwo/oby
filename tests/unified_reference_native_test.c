#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "compiler/frontend.h"
#include "backend/bytecode.h"
#include "bytecode/image.h"
#include "vm/vm.h"

typedef struct { int32_t id; double weight; } Vertex;
typedef struct { uint8_t *byte; int32_t *integer; double *real; Vertex *vertex; int32_t **nested; } Args;
static int failures, calls;
static int32_t returned;
static void inspect(void *args, void *result) {
    (void)result;
    Args a;
    memcpy(&a, args, sizeof a);
    if ((uintptr_t)a.integer % _Alignof(int32_t) ||
        (uintptr_t)a.real % _Alignof(double) ||
        (uintptr_t)a.vertex % _Alignof(Vertex) ||
        (uintptr_t)a.nested % _Alignof(int32_t *)) { failures++; return; }
    if (*a.byte != 7 || *a.integer != 10 || *a.real != 2.5 || a.vertex->id != 42 ||
        a.vertex->weight != 0.5 || *a.nested != a.integer) failures++;
    *a.integer = 11;
    *a.real = 3.5;
    a.vertex->id = 43;
    **a.nested = 12;
    calls++;
}
static void check(void *args, void *result) {
    (void)result;
    int32_t value;
    memcpy(&value, args, sizeof value);
    if (value != 1) failures++;
}
static void return_pointer(void *args, void *result) {
    (void)args;
    returned = 70;
    int32_t *pointer = &returned;
    memcpy(result, &pointer, sizeof pointer);
}
static NativeFn resolve_function(void *context, const NativeDecl *declaration) {
    (void)context;
    if (!strcmp(declaration->name, "inspect")) return inspect;
    if (!strcmp(declaration->name, "check")) return check;
    if (!strcmp(declaration->name, "return_pointer")) return return_pointer;
    return NULL;
}
static const char *invoke(const NativeBinding *binding, void *args, void *result) {
    void *context = binding->context;
    NativeFn fn = binding->function;
    (void)context; fn(args, result); return NULL;
}
static const char *empty_prelude(void *context, const char *path) {
    (void)context; (void)path; return "";
}
static NativeBinding resolve(void *context, const NativeDecl *declaration) {
    NativeFn function = resolve_function(context, declaration);
    return function ? (NativeBinding){context, function, invoke} : (NativeBinding){0};
}
int main(void) {
    const char text[] =
        "Vertex := struct { int id; double weight }\n"
        "inspect := extern inspect(ref<byte> b, ref<int> i, ref<double> r, ref<Vertex> v, ref<ref<int>> n)\n"
        "check := extern check(int v)\n"
        "pointer := extern return_pointer() -> ref<int>\n"
        "run := (byte padding) {\n"
        " byte b = 7\n int i = 10\n double r = 2.5\n Vertex v = [42, 0.5]\n"
        " ref<int> alias = i\n inspect(b, i, r, v, ref alias)\n"
        " check(i == 12 and r == 3.5 and v.id == 43)\n"
        " ref<int> external = pointer()\n external += 2\n check(external == 72)\n"
        "}\n run(1)\n"
        "byte gb = 7\nint gi = 10\ndouble gr = 2.5\nVertex gv = [42, 0.5]\n"
        "ref<int> ga = gi\ninspect(gb, gi, gr, gv, ref ga)\n"
        "check(gi == 12 and gr == 3.5 and gv.id == 43)\n";
    const NativeDecl decls[] = {
        {"inspect", "(ref<byte>, ref<int>, ref<double>, ref<Vertex>, ref<ref<int>>) -> void", true, false, 0},
        {"check", "(int) -> void", true, false, 0},
        {"return_pointer", "() -> ref<int>", true, false, 0}
    };
    char *source = malloc(sizeof text);
    if (!source) return 1;
    memcpy(source, text, sizeof text);
    Frontend f;
    frontend_init(&f);
    f.read_source = empty_prelude;
    f.natives = (NativeCatalog){decls, 3};
    if (!frontend_run(&f, "native_refs.oby", source)) return 1;
    BytecodeProgram *program = bytecode_generate(&f.sema, &f.arena);
    frontend_free(&f);
    if (!program) return 1;
    NativeHost host = {NULL, resolve};
    VM vm;
    vm_init(&vm, program->global_size, &host);
    if (vm_run(&vm, program->main)) return 1;
    vm_free(&vm);
    size_t length;
    unsigned char *bytes = image_write((Function **)array_data(program->functions),
        array_length(program->functions), 0, program->global_size, &length);
    bytecode_program_free(program);
    if (!bytes || image_run(bytes, length, &host)) return 1;
    free(bytes);
    if (calls != 4 || failures || returned != 72) return 1;
    puts("aligned scalar/struct/nested C references survive compiler teardown and image reload");
    return 0;
}

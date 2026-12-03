#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "compiler/frontend.h"
#include "compiler/ast_emit.h"
#include "backend/bytecode.h"
#include "bytecode/image.h"
#include "vm/vm.h"

typedef struct { float x, y; } Vec;
typedef struct { uint8_t tag; int32_t id; double weight; Vec position; } Item;
typedef struct { double value; uint8_t tag; } Tail;
typedef struct { uint8_t prefix; Item value; int32_t suffix; } Args;
static int calls, failures;
static void transform(void *args, void *result) {
    Args a;
    memcpy(&a, args, sizeof a);
    if (a.prefix != 3 || a.suffix != 9 || a.value.tag != 7 || a.value.id != 40 ||
        a.value.weight != 2.5 || a.value.position.x != 1.0f || a.value.position.y != 2.0f)
        failures++;
    a.value.id += 2;
    a.value.position.y = 8.0f;
    /* Deliberately change the padding: value equality must ignore it. */
    memset((unsigned char *)&a.value + 1, 0xa5, offsetof(Item, id) - 1);
    memcpy(result, &a.value, sizeof a.value);
    calls++;
}
static void verify(void *args, void *result) {
    (void)result;
    Item a;
    memcpy(&a, args, sizeof a);
    if (a.id != 42 || a.tag != 7 || a.weight != 2.5 || a.position.y != 8.0f) failures++;
    calls++;
}
static void verify_tail(void *args, void *result) {
    (void)result;
    Tail tail;
    memcpy(&tail, args, sizeof tail);
    if (tail.value != 3.5 || tail.tag != 7) failures++;
    const unsigned char *bytes = args;
    for (size_t i = offsetof(Tail, tag) + sizeof tail.tag; i < sizeof tail; i++)
        if (bytes[i]) failures++;
    calls++;
}
static void check_equal(void *args, void *result) {
    (void)result;
    int32_t equal;
    memcpy(&equal, args, sizeof equal);
    if (equal != 1) failures++;
}
static NativeFn resolve_function(void *ctx, const NativeDecl *decl) {
    (void)ctx;
    if (!strcmp(decl->name, "mixed_transform")) return transform;
    if (!strcmp(decl->name, "mixed_verify")) return verify;
    if (!strcmp(decl->name, "mixed_tail")) return verify_tail;
    if (!strcmp(decl->name, "mixed_check")) return check_equal;
    return NULL;
}
static const char *invoke(const NativeBinding *binding, void *args, void *result) {
    void *ctx = binding->context;
    NativeFn fn = binding->function;
    (void)ctx; fn(args, result); return NULL;
}
static const char *empty_prelude(void *ctx, const char *path) {
    (void)ctx; (void)path; return "";
}
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "line %d: %s\n", __LINE__, #c); return 1; } } while (0)
static NativeBinding resolve(void *context, const NativeDecl *declaration) {
    NativeFn function = resolve_function(context, declaration);
    return function ? (NativeBinding){context, function, invoke} : (NativeBinding){0};
}
int main(void) {
    char source[] =
        "Vec := struct { float x; float y }\n"
        "Tail := struct { double value; byte tag }\n"
        "Item := struct { byte tag; int id; double weight; Vec position }\n"
        "transform := extern mixed_transform(byte prefix, Item item, int suffix) -> Item\n"
        "verify := extern mixed_verify(Item item)\n"
        "verify_tail := extern mixed_tail(Tail tail)\n"
        "check := extern mixed_check(int equal)\n"
        "item := Item(7, 40, 2.5, Vec(1, 2))\n"
        "verify_tail(Tail(3.5, 7))\n"
        "result := transform(3, item, 9)\n"
        "verify(result)\n"
        "Item expected = [7, 42, 2.5, [1.0f, 8.0f]]\n"
        "check(result == expected)\n"
        "check(not (result != expected))\n"
        "switch result { case expected { check(1) } default { check(0) } }\n"
        "verify(transform(3, [7, 40, 2.5, [1.0f, 2.0f]], 9))\n";
    const NativeDecl decls[] = {
        {"mixed_transform", "(byte, Item, int) -> Item", false, false, 0},
        {"mixed_verify", "(Item) -> void", false, false, 0},
        {"mixed_check", "(int) -> void", false, false, 0},
        {"mixed_tail", "(Tail) -> void", false, false, 0}
    };
    Frontend f;
    frontend_init(&f);
    f.natives = (NativeCatalog){decls, 4};
    f.read_source = empty_prelude;
    char *owned_source = malloc(sizeof source);
    CHECK(owned_source);
    memcpy(owned_source, source, sizeof source);
    CHECK(frontend_run(&f, "layout.oby", owned_source));
    Symbol *symbol = scope_lookup(f.sema.global, "Item");
    CHECK(symbol);
    Type *item = symbol->type;
    CHECK(type_size(item) == sizeof(Item));
    CHECK(type_align(item) == _Alignof(Item));
    CHECK(type_packed_offset(item, 0) == offsetof(Item, tag));
    CHECK(type_packed_offset(item, 1) == offsetof(Item, id));
    CHECK(type_packed_offset(item, 2) == offsetof(Item, weight));
    CHECK(type_packed_offset(item, 3) == offsetof(Item, position));
    Type *tail = scope_lookup(f.sema.global, "Tail")->type;
    CHECK(type_size(tail) == sizeof(Tail));
    CHECK(type_align(tail) == _Alignof(Tail));
    CHECK(type_packed_offset(tail, 1) == offsetof(Tail, tag));
    BytecodeProgram *program = bytecode_generate(&f.sema, &f.arena);
    CHECK(program);
    frontend_free(&f);
    NativeHost host = {NULL, resolve};
    VM vm;
    vm_init(&vm, program->global_size, &host);
    CHECK(vm_run(&vm, program->main) == 0);
    vm_free(&vm);
    CHECK(calls == 5 && failures == 0);
    size_t size;
    unsigned char *bytes = image_write((Function **)array_data(program->functions),
        array_length(program->functions), 0, program->global_size, &size);
    bytecode_program_free(program);
    CHECK(bytes);
    CHECK(image_run(bytes, size, &host) == 0);
    free(bytes);
    CHECK(calls == 10 && failures == 0);
    puts("mixed inline layouts match C and survive native calls and serialization");
    return 0;
}

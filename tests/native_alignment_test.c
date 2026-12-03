#include <assert.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include "backend/bytecode.h"
#include "compiler/frontend.h"
#include "native/native.h"
#include "vm/vm.h"

typedef struct { uint8_t tag; double value; String *text; } ProbeArgs;
typedef struct { String *self; uint8_t tag; double value; } MethodArgs;

static void probe(void *arguments, void *result) {
    assert((uintptr_t)arguments % _Alignof(ProbeArgs) == 0);
    assert((uintptr_t)result % _Alignof(double) == 0);
    ProbeArgs *input = arguments;
    assert(input->text && input->text->length);
    *(double *)result = input->value + input->tag;
}
static void method(void *arguments, void *result) {
    assert((uintptr_t)arguments % _Alignof(MethodArgs) == 0);
    assert((uintptr_t)result % _Alignof(double) == 0);
    MethodArgs *input = arguments;
    assert(input->self && input->self->length);
    *(double *)result = input->value + input->tag;
}

int main(void) {
    assert(native_add_borrowing("alignment_probe", probe, "(byte, double, String) -> double", false));
    assert(native_add_borrowing("alignment_method", method, "(String, byte, double) -> double", false));
    const char *script =
        "probe := extern alignment_probe(byte tag, double value, String text) -> double\n"
        "String.aligned := extern alignment_method(byte tag, double value) -> double\n"
        "work := (byte tag) -> double {\n"
        "    text := \"prefix ${int(tag)}\"\n"
        "    joined := \"${text}\" + \" suffix\"\n"
        "    assert(probe(tag, 3.5, joined) == double(4.5))\n"
        "    alias := probe\n"
        "    assert(alias(tag, 3.5, joined) == double(4.5))\n"
        "    bound := joined.aligned\n"
        "    return bound(tag, 3.5)\n"
        "}\n"
        "assert(work(byte(1)) == double(4.5))\n";
    char *source = malloc(strlen(script) + 1);
    assert(source);
    strcpy(source, script);
    Frontend frontend;
    frontend_init(&frontend);
    frontend.natives = native_catalog();
    assert(frontend_run(&frontend, "native_alignment.oby", source));
    BytecodeProgram *program = bytecode_generate(&frontend.sema, &frontend.arena);
    assert(program);
    frontend_free(&frontend);
    VM vm;
    vm_init(&vm, program->global_size, native_host());
    assert(vm_run(&vm, program->main) == 0);
    vm_free(&vm);
    bytecode_program_free(program);
    puts("native argument/result blocks are aligned for direct calls, thunks, bound methods and interpolation");
    return 0;
}

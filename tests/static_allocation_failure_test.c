#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include "compiler/frontend.h"
#include "backend/bytecode.h"
#include "native/native.h"
#include "vm/vm.h"

/* Linked with --wrap only for this test. Production allocation paths acquire
   no fault-injection branches or ownership bookkeeping. Fail one allocation
   at a time, including native allocations and VM stack growth. */
void *__real_malloc(size_t size);
void *__real_calloc(size_t count, size_t size);
void *__real_realloc(void *pointer, size_t size);
static size_t fail_at = SIZE_MAX;
static size_t calls;
static bool fail(void) { return fail_at != SIZE_MAX && calls++ == fail_at; }
void *__wrap_malloc(size_t size) { return fail() ? NULL : __real_malloc(size); }
void *__wrap_calloc(size_t count, size_t size) { return fail() ? NULL : __real_calloc(count, size); }
void *__wrap_realloc(void *pointer, size_t size) { return fail() ? NULL : __real_realloc(pointer, size); }

int main(void) {
    const char *text =
        "Node := type { text := \"\"; Node child = null }\n"
        "accept := (move Node node) {}\n"
        "work := () {\n"
        "    doc := Json::parse(\"{\\\"key\\\":[1,{\\\"text\\\":\\\"value\\\"}]}\")\n"
        "    if doc != null { doc.to_string() }\n"
        "    Node root = { text = \"root ${1}\"; child = { text = \"child ${2}\" } }\n"
        "    values := List<Node>()\n"
        "    for (i := 0; i < 12; i += 1) { values.push({ text = \"value ${i}\" }) }\n"
        "    map := Map<String, Node>()\n"
        "    map.set(\"key ${1}\", { text = \"entry ${2}\" })\n"
        "    accept(root)\n"
        "}\nwork()\n";
    native_init();
    char *source = malloc(strlen(text) + 1);
    if (!source) return 1;
    strcpy(source, text);
    Frontend frontend;
    frontend_init(&frontend);
    frontend.natives = native_catalog();
    if (!frontend_run(&frontend, "static_failures.oby", source)) return 1;
    BytecodeProgram *program = bytecode_generate(&frontend.sema, &frontend.arena);
    if (!program) return 1;
    size_t errors = 0;
    for (size_t iteration = 0; iteration < 512; iteration++) {
        VM vm;
        vm_init(&vm, program->global_size, native_host());
        calls = 0;
        fail_at = iteration ? iteration - 1 : SIZE_MAX; /* warm native caches first */
        int status = vm_run(&vm, program->main);
        fail_at = SIZE_MAX;
        if (status) errors++;
        vm_free(&vm);
    }
    bytecode_program_free(program);
    frontend_free(&frontend);
    if (!errors) return 1;
    puts("allocation failures preserve valid cleanup across objects, arrays and natives");
    return 0;
}

#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <ffi.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "backend/bytecode.h"
#include "compiler/frontend.h"
#include "native/native.h"
#include "vm/vm.h"

void *__real_malloc(size_t size);
void *__real_calloc(size_t count, size_t size);
void *__real_realloc(void *pointer, size_t size);
void *__real_ffi_closure_alloc(size_t size, void **code);
static bool counting, refuse_closure;
static size_t calls, fail_at = SIZE_MAX;
static bool fail(void) { return counting && calls++ == fail_at; }
void *__wrap_malloc(size_t size) { return fail() ? NULL : __real_malloc(size); }
void *__wrap_calloc(size_t count, size_t size) { return fail() ? NULL : __real_calloc(count, size); }
void *__wrap_realloc(void *pointer, size_t size) { return fail() ? NULL : __real_realloc(pointer, size); }
void *__wrap_ffi_closure_alloc(size_t size, void **code) { return refuse_closure ? NULL : __real_ffi_closure_alloc(size, code); }
int main(void) {
    const char *text =
        "type Fn = (int) -> int\n"
        "launch := () -> int {\n"
        "    state := [40]\n"
        "    operation := (int value) [move state] -> int { return state[0] + value }\n"
        "    callback := Callback<Fn>(move operation)\n"
        "    assert(callback.error() == \"\")\n"
        "    return callback.pointer()(2)\n"
        "}\n";
    Frontend frontend;
    frontend_init(&frontend); frontend.natives = native_catalog();
    assert(frontend_run(&frontend, "callback-allocation.oby", strdup(text)));
    BytecodeProgram *program = bytecode_generate(&frontend.sema, &frontend.arena); assert(program);
    Function *launch = NULL;
    for (size_t i = 0; i < program->functions->length; i++) {
        Function *fn = *(Function **)array_get(program->functions, i);
        if (fn->name && !strcmp(fn->name, "launch")) launch = fn;
    }
    assert(launch);
    VM vm; vm_init(&vm, program->global_size, native_host());
    assert(!vm_run(&vm, program->main));
    frontend_free(&frontend); bytecode_program_free(program);
    int32_t result; VMError error;
    assert(!vm_call(&vm, (Obj *)launch, NULL, 0, &result, sizeof result, &error) && result == 42);
    counting = true; calls = 0;
    assert(!vm_call(&vm, (Obj *)launch, NULL, 0, &result, sizeof result, &error) && result == 42);
    counting = false;
    size_t total = calls, failures = 0; assert(total > 10 && total < 512);
    for (size_t i = 0; i < total; i++) {
        result = -777; calls = 0; fail_at = i; counting = true;
        int status = vm_call(&vm, (Obj *)launch, NULL, 0, &result, sizeof result, &error);
        counting = false; fail_at = SIZE_MAX;
        assert(!vm.frame_count);
        if (status) { assert(error.message[0] && result == -777); failures++; }
        else assert(result == 42);
    }
    assert(failures > 10);
    refuse_closure = true;
    assert(vm_call(&vm, (Obj *)launch, NULL, 0, &result, sizeof result, &error));
    refuse_closure = false;
    assert(strstr(error.message, "executable C callback bridge"));
    assert(!vm_call(&vm, (Obj *)launch, NULL, 0, &result, sizeof result, &error) && result == 42);
    assert(vm_close(&vm));
    puts("callback allocation and executable-bridge failures unwind moved captures and permit retry");
    return 0;
}

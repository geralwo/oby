#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "backend/bytecode.h"
#include "compiler/frontend.h"
#include "native/native.h"
#include "vm/vm.h"

typedef int (*NumberFn)(int);
typedef struct { NumberFn operation; int result; } Call;
static void *foreign_call(void *input) { Call *call = input; call->result = call->operation(21); return NULL; }
static Function *find(BytecodeProgram *program, const char *name) {
    for (size_t i = 0; i < program->functions->length; i++) {
        Function *fn = *(Function **)array_get(program->functions, i);
        if (fn->name && !strcmp(fn->name, name)) return fn;
    }
    abort();
}
int main(void) {
    const char *source =
        "type Fn = (int) -> int\n"
        "Callback<Fn> saved_callback = null\n"
        "twice := (int value) -> int { return value * 2 }\n"
        "destroy_self := (int value) -> int { free($saved_callback); return value }\n"
        "setup := () -> cfunc<Fn> { $saved_callback = Callback<Fn>(twice); return $saved_callback.pointer() }\n"
        "setup_destroy := () -> cfunc<Fn> { $saved_callback = Callback<Fn>(destroy_self); return $saved_callback.pointer() }\n"
        "cleared := () -> bool { return $saved_callback == null }\n";
    Frontend frontend;
    frontend_init(&frontend); frontend.natives = native_catalog();
    assert(frontend_run(&frontend, "host-callback.oby", strdup(source)));
    BytecodeProgram *program = bytecode_generate(&frontend.sema, &frontend.arena); assert(program);
    Function *setup = find(program, "setup"), *setup_destroy = find(program, "setup_destroy"), *cleared = find(program, "cleared");
    VM vm; vm_init(&vm, program->global_size, native_host());
    assert(!vm_run(&vm, program->main));
    frontend_free(&frontend); bytecode_program_free(program);
    VMError error; NumberFn pointer = NULL;
    assert(!vm_call(&vm, (Obj *)setup, NULL, 0, &pointer, sizeof pointer, &error));
    assert(pointer && pointer(21) == 42); /* caller is outside an observed ffi_call */
    Call call = {pointer, 0}; pthread_t thread;
    assert(!pthread_create(&thread, NULL, foreign_call, &call));
    assert(!pthread_join(thread, NULL) && call.result == 42);
    assert(!vm_call(&vm, (Obj *)setup_destroy, NULL, 0, &pointer, sizeof pointer, &error));
    assert(pointer(21) == 0 && vm.deferred_callbacks);
    uint8_t empty = 0;
    assert(!vm_call(&vm, (Obj *)cleared, NULL, 0, &empty, sizeof empty, &error) && empty);
    assert(vm_close(&vm) && !vm.deferred_callbacks);
    puts("retained host callbacks enter idle/foreign contexts and defer active cleanup beyond unobserved C callers");
    return 0;
}

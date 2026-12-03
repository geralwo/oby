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

typedef struct {
    VM *vm;
    pthread_barrier_t *barrier;
    pthread_mutex_t mutex;
    pthread_cond_t condition;
    bool ready, released;
} HostState;
typedef struct {
    Function *entry, *work, *meet;
    size_t globals;
    pthread_barrier_t *barrier;
    int number;
} Worker;

static void unused(void *arguments, void *result) { (void)arguments; (void)result; }
static const char *meet(const NativeBinding *binding, void *arguments, void *result) {
    (void)arguments; (void)result;
    HostState *state = binding->context;
    pthread_barrier_wait(state->barrier);
    return NULL;
}
static const char *hold(const NativeBinding *binding, void *arguments, void *output) {
    (void)arguments;
    HostState *state = binding->context;
    VMError error;
    assert(!vm_close(state->vm)); /* same-thread destruction is also rejected */
    assert(vm_prepare(state->vm, state->vm->program, &error));
    assert(strstr(error.message, "busy"));
    pthread_mutex_lock(&state->mutex);
    state->ready = true;
    pthread_cond_signal(&state->condition);
    while (!state->released) pthread_cond_wait(&state->condition, &state->mutex);
    pthread_mutex_unlock(&state->mutex);
    int32_t result = 42;
    memcpy(output, &result, sizeof result);
    return NULL;
}
static NativeBinding resolve(void *context, const NativeDecl *declaration) {
    if (!strcmp(declaration->name, "context_meet")) return (NativeBinding){context, NULL, meet};
    if (!strcmp(declaration->name, "context_hold")) return (NativeBinding){context, NULL, hold};
    const NativeHost *standard = native_host();
    return standard->resolve(standard->context, declaration);
}
static Function *find_function(BytecodeProgram *program, const char *name) {
    for (size_t i = 0; i < program->functions->length; i++) {
        Function *fn = *(Function **)array_get(program->functions, i);
        if (fn->name && !strcmp(fn->name, name)) return fn;
    }
    return NULL;
}
static void *worker_main(void *argument) {
    Worker *worker = argument;
    VM vm;
    HostState state = {.vm = &vm, .barrier = worker->barrier};
    NativeHost host = {&state, resolve};
    vm_init(&vm, worker->globals, &host);
    VMError error;
    assert(vm_prepare(&vm, worker->entry, &error) == 0);
    assert(vm_run(&vm, worker->entry) == 0);
    /* Each VM is inside native dispatch at once. A process-wide interpreter
       lock would deadlock this bounded-by-the-test-harness barrier. */
    assert(vm_call(&vm, (Obj *)worker->meet, NULL, 0, NULL, 0, &error) == 0);
    int32_t input = worker->number * 100, result;
    for (int i = 1; i <= 30; i++) {
        assert(vm_call(&vm, (Obj *)worker->work, &input, sizeof input, &result, sizeof result, &error) == 0);
        assert(result == input * 2 + i && vm.frame_count == 0);
    }
    assert(vm_run(&vm, worker->entry) == 0);
    assert(vm_call(&vm, (Obj *)worker->work, &input, sizeof input, &result, sizeof result, &error) == 0);
    assert(result == input * 2 + 1);
    assert(vm_close(&vm));
    return NULL;
}

typedef struct { VM *vm; Function *function; int32_t result; } HoldingCall;
static void *holding_main(void *argument) {
    HoldingCall *call = argument;
    VMError error;
    assert(vm_call(call->vm, (Obj *)call->function, NULL, 0, &call->result, sizeof call->result, &error) == 0);
    return NULL;
}

int main(void) {
    assert(native_add_borrowing("context_meet", unused, "() -> void", false));
    assert(native_add_borrowing("context_hold", unused, "() -> int", false));
    const char *text =
        "meet := extern context_meet()\n"
        "hold := extern context_hold() -> int\n"
        "stamp := 0\n"
        "meet_work := () { meet() }\n"
        "hold_work := () -> int { return hold() }\n"
        "work := (int n) -> int {\n"
        "    for (i := 0; i < 10; i += 1) { text := \"worker ${n}:${i}\"; assert(text.length > 0) }\n"
        "    $stamp += 1\n"
        "    return n * 2 + $stamp\n"
        "}\n";
    char *source = malloc(strlen(text) + 1);
    assert(source);
    strcpy(source, text);
    Frontend frontend;
    frontend_init(&frontend);
    frontend.natives = native_catalog();
    assert(frontend_run(&frontend, "contexts.oby", source));
    BytecodeProgram *program = bytecode_generate(&frontend.sema, &frontend.arena);
    assert(program);
    frontend_free(&frontend);
    Function *entry = program->main, *work = find_function(program, "work");
    Function *meeting = find_function(program, "meet_work"), *holding = find_function(program, "hold_work");
    assert(work && meeting && holding);
    size_t globals = program->global_size;
    BytecodeStorage *storage = bytecode_storage_retain(program->storage);
    bytecode_program_free(program);
    pthread_barrier_t barrier;
    assert(pthread_barrier_init(&barrier, NULL, 4) == 0);
    pthread_t threads[4];
    Worker workers[4];
    for (int i = 0; i < 4; i++) {
        workers[i] = (Worker){entry, work, meeting, globals, &barrier, i};
        assert(pthread_create(&threads[i], NULL, worker_main, &workers[i]) == 0);
    }
    for (int i = 0; i < 4; i++) assert(pthread_join(threads[i], NULL) == 0);
    pthread_barrier_destroy(&barrier);

    VM vm;
    HostState state = {.vm = &vm};
    pthread_mutex_init(&state.mutex, NULL);
    pthread_cond_init(&state.condition, NULL);
    NativeHost host = {&state, resolve};
    vm_init(&vm, globals, &host);
    VMError error;
    int32_t input = 20, result = 777;
    assert(vm_call(&vm, (Obj *)work, &input, sizeof input, &result, sizeof result, &error));
    assert(strstr(error.message, "prepared") && result == 777);
    assert(vm_run(&vm, entry) == 0);
    HoldingCall call = {&vm, holding, 0};
    assert(pthread_create(&threads[0], NULL, holding_main, &call) == 0);
    pthread_mutex_lock(&state.mutex);
    while (!state.ready) pthread_cond_wait(&state.condition, &state.mutex);
    pthread_mutex_unlock(&state.mutex);
    assert(vm_call(&vm, (Obj *)work, &input, sizeof input, &result, sizeof result, &error));
    assert(strstr(error.message, "busy") && result == 777);
    assert(vm_prepare(&vm, entry, &error) && !vm_close(&vm));
    pthread_mutex_lock(&state.mutex);
    state.released = true;
    pthread_cond_signal(&state.condition);
    pthread_mutex_unlock(&state.mutex);
    assert(pthread_join(threads[0], NULL) == 0 && call.result == 42);
    /* The VM can migrate back to the main thread once the worker leaves. */
    assert(vm_call(&vm, (Obj *)work, &input, sizeof input, &result, sizeof result, &error) == 0);
    assert(result == 41);
    assert(vm_close(&vm));
    vm_init(&vm, 0, &host);
    assert(vm_prepare(&vm, entry, &error) && strstr(error.message, "too small"));
    assert(vm_close(&vm));
    pthread_cond_destroy(&state.condition);
    pthread_mutex_destroy(&state.mutex);
    bytecode_storage_release(storage);
    puts("independent VMs overlap safely; active-VM admission and idle thread migration are enforced");
    return 0;
}

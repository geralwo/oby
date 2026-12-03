#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <pthread.h>
#include <errno.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include "backend/bytecode.h"
#include "compiler/frontend.h"
#include "native/native.h"
#include "vm/shared.h"

void *__real_malloc(size_t size);
void *__real_calloc(size_t count, size_t size);
void *__real_realloc(void *pointer, size_t size);
int __real_pthread_mutex_init(pthread_mutex_t *mutex, const pthread_mutexattr_t *attr);
static size_t refuse = SIZE_MAX, allocations;
static bool refuse_mutex;
static bool fails(void) { return refuse != SIZE_MAX && allocations++ == refuse; }
void *__wrap_malloc(size_t size) { return fails() ? NULL : __real_malloc(size); }
void *__wrap_calloc(size_t count, size_t size) { return fails() ? NULL : __real_calloc(count, size); }
void *__wrap_realloc(void *pointer, size_t size) { return fails() ? NULL : __real_realloc(pointer, size); }
int __wrap_pthread_mutex_init(pthread_mutex_t *mutex, const pthread_mutexattr_t *attr) {
    return refuse_mutex ? EAGAIN : __real_pthread_mutex_init(mutex, attr);
}
int main(void) {
    Frontend frontend;
    frontend_init(&frontend); frontend.natives = native_catalog();
    assert(frontend_run(&frontend, "shared-oom.oby", strdup(
        "read := (ref<int[]> values) -> int { return values[0] }\n")));
    BytecodeProgram *program = bytecode_generate(&frontend.sema, &frontend.arena);
    assert(program);
    Function *operation = NULL;
    for (size_t i = 0; i < program->functions->length; i++) {
        Function *fn = *(Function **)array_get(program->functions, i);
        if (fn->name && !strcmp(fn->name, "read")) operation = fn;
    }
    assert(operation);
    uint32_t drop = operation->concurrency.parameters[0].borrow_drop;
    Array *values = array_new(sizeof(int32_t));
    int32_t number = 42;
    assert(values && !array_push(values, &number));
    Array *original = values;
    VMError error;
    Obj *shared = NULL;
    size_t failures = 0;
    for (size_t i = 0; i < 128; i++) {
        allocations = 0; refuse = i;
        shared = vm_shared_create(operation, &values, sizeof values, CONCURRENCY_TRANSFER_OWNED, drop, &error);
        refuse = SIZE_MAX;
        /* Debug allocation statistics may add optional allocations: success
           at one fault point does not mean later allocations are covered. */
        if (shared) {
            assert(!values);
            ob_destroy(NULL, DROP_NONE, shared);
            values = array_new(sizeof(int32_t));
            assert(values && !array_push(values, &number));
            original = values;
            continue;
        }
        assert(values == original && values->length == 1 && *(int32_t *)values->buffer == 42);
        assert(strstr(error.message, "out of memory"));
        failures++;
    }
    assert(values && failures >= 3);
    shared = vm_shared_create(operation, &values, sizeof values, CONCURRENCY_TRANSFER_OWNED, drop, &error);
    assert(shared && !values);
    allocations = 0; refuse = 0;
    assert(!vm_shared_clone(shared, program->storage, &error));
    refuse = SIZE_MAX;
    assert(strstr(error.message, "out of memory"));
    Obj *copy = vm_shared_clone(shared, program->storage, &error);
    assert(copy && copy != shared);
    values = array_new(sizeof(int32_t));
    assert(values && !array_push(values, &number));
    original = values;
    refuse_mutex = true;
    assert(!vm_shared_create(operation, &values, sizeof values, CONCURRENCY_TRANSFER_OWNED, drop, &error));
    refuse_mutex = false;
    assert(values == original && strstr(error.message, "mutex"));
    ob_destroy(operation->schema, drop, (Obj *)values);
    VM vm;
    vm_init(&vm, program->global_size, native_host());
    assert(!vm_prepare(&vm, program->main, &error));
    int32_t result = -1;
    /* Rejecting a result buffer must release the lock and preserve the data. */
    assert(vm_shared_with_lock(&vm, shared, (Obj *)operation, &result, 0, &error));
    assert(!vm_shared_with_lock(&vm, copy, (Obj *)operation, &result, sizeof result, &error) && result == 42);
    assert(vm_close(&vm));
    frontend_free(&frontend); bytecode_program_free(program);
    ob_destroy(NULL, DROP_NONE, shared);
    ob_destroy(NULL, DROP_NONE, copy);
    puts("Shared adoption/clone allocation and mutex failures preserve owners and allow retry");
    return 0;
}

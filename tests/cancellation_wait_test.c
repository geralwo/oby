#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include "bytecode/program.h"
#include "vm/cancellation.h"

int __real_pthread_mutex_init(pthread_mutex_t *mutex, const pthread_mutexattr_t *attr);
int __real_pthread_cond_init(pthread_cond_t *condition, const pthread_condattr_t *attr);
static _Thread_local bool refuse_mutex, refuse_condition;
int __wrap_pthread_mutex_init(pthread_mutex_t *mutex, const pthread_mutexattr_t *attr) {
    return refuse_mutex ? EAGAIN : __real_pthread_mutex_init(mutex, attr);
}
int __wrap_pthread_cond_init(pthread_cond_t *condition, const pthread_condattr_t *attr) {
    return refuse_condition ? EAGAIN : __real_pthread_cond_init(condition, attr);
}
typedef struct { Obj *token; BytecodeStorage *storage; pthread_barrier_t *barrier; } Work;
static void *run(void *context) {
    Work *work = context;
    WaitEvent event;
    VMError error;
    CancellationRegistration registration = {0};
    assert(!wait_event_init(&event));
    assert(!vm_cancellation_register(work->token, work->storage, &registration, &event, &error));
    pthread_barrier_wait(work->barrier);
    assert(!wait_event_wait(&event));
    assert(vm_cancellation_registered_query(&registration));
    vm_cancellation_unregister(&registration);
    wait_event_destroy(&event);
    for (int i = 0; i < 300; i++) {
        assert(!wait_event_init(&event));
        assert(!vm_cancellation_register(work->token, work->storage, &registration, &event, &error));
        assert(!wait_event_wait(&event));
        vm_cancellation_unregister(&registration);
        wait_event_destroy(&event);
    }
    ob_destroy(NULL, DROP_NONE, work->token);
    return NULL;
}
int main(void) {
    Function *entry = function_new("cancellation waits");
    DropSchema *schema = drop_schema_new();
    assert(entry && schema);
    entry->schema = schema;
    function_emit(entry, INSTR_ABC(OP_HALT, 0, 0, 0));
    BytecodeStorage *storage = bytecode_storage_create(&entry, 1, 0, schema, NULL);
    assert(storage);
    VMError error;
    refuse_mutex = true;
    assert(!vm_cancellation_source(entry, &error));
    WaitEvent event;
    assert(wait_event_init(&event));
    refuse_mutex = false;
    refuse_condition = true;
    assert(wait_event_init(&event));
    refuse_condition = false;
    assert(!wait_event_init(&event));
    assert(!wait_event_signal(&event) && !wait_event_wait(&event));
    wait_event_destroy(&event);
    Obj *source = vm_cancellation_source(entry, &error);
    Obj *token = vm_cancellation_token(source, storage, &error);
    assert(source && token);
    enum { COUNT = 6 };
    Work work[COUNT]; pthread_t threads[COUNT]; pthread_barrier_t barrier;
    assert(!pthread_barrier_init(&barrier, NULL, COUNT + 1));
    for (int i = 0; i < COUNT; i++) {
        work[i] = (Work){vm_cancellation_clone(token, storage, &error), storage, &barrier};
        assert(work[i].token && !pthread_create(&threads[i], NULL, run, &work[i]));
    }
    pthread_barrier_wait(&barrier);
    for (int i = 0; i < 300; i++) assert(!vm_cancellation_request(source, storage, &error));
    for (int i = 0; i < COUNT; i++) assert(!pthread_join(threads[i], NULL));
    assert(!pthread_barrier_destroy(&barrier));
    assert(!wait_event_init(&event));
    CancellationRegistration registration = {0};
    assert(!vm_cancellation_register(token, storage, &registration, &event, &error));
    assert(vm_cancellation_register(token, storage, &registration, &event, &error));
    bytecode_storage_release(storage);
    ob_destroy(NULL, DROP_NONE, source);
    ob_destroy(NULL, DROP_NONE, token);
    assert(!wait_event_wait(&event));
    assert(vm_cancellation_registered_query(&registration));
    vm_cancellation_unregister(&registration);
    vm_cancellation_unregister(&registration);
    wait_event_destroy(&event);
    puts("cancellation wakes registered waits without lost signals; detach races, initialization failures and state lifetimes are safe");
    return 0;
}

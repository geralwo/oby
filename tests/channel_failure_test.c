#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "bytecode/program.h"
#include "core/array.h"
#include "vm/channel.h"
#include "vm/cancellation.h"

void *__real_calloc(size_t count, size_t size);
int __real_pthread_mutex_init(pthread_mutex_t *mutex, const pthread_mutexattr_t *attributes);
int __real_pthread_cond_init(pthread_cond_t *condition, const pthread_condattr_t *attributes);
static size_t refuse = SIZE_MAX, allocations;
static int mutex_failure = -1, condition_failure, wait_failure;
void *__wrap_calloc(size_t count, size_t size) {
    return refuse != SIZE_MAX && allocations++ == refuse ? NULL : __real_calloc(count, size);
}
int __wrap_pthread_mutex_init(pthread_mutex_t *mutex, const pthread_mutexattr_t *attributes) {
    if (mutex_failure >= 0 && mutex_failure-- == 0) return EAGAIN;
    return __real_pthread_mutex_init(mutex, attributes);
}
int __wrap_pthread_cond_init(pthread_cond_t *condition, const pthread_condattr_t *attributes) {
    return condition_failure ? EAGAIN : __real_pthread_cond_init(condition, attributes);
}
int __wrap_pthread_cond_wait(pthread_cond_t *condition, pthread_mutex_t *mutex) {
    (void)condition; (void)mutex;
    assert(wait_failure);
    return EINVAL;
}
static void reset(void) { refuse = SIZE_MAX; mutex_failure = -1; condition_failure = wait_failure = 0; }
int main(void) {
    Function *entry = function_new("channel failures");
    DropSchema *schema = drop_schema_new();
    assert(entry && schema);
    uint32_t array_drop = drop_schema_add(schema, OBJ_ARRAY);
    assert(array_drop != DROP_NONE);
    schema->types[array_drop].stride = sizeof(int32_t);
    schema->types[array_drop].element = DROP_NONE;
    entry->schema = schema;
    function_emit(entry, INSTR_ABC(OP_HALT, 0, 0, 0));
    BytecodeStorage *storage = bytecode_storage_create(&entry, 1, 0, schema, NULL);
    assert(storage);
    VMError error;
    for (size_t i = 0; i < 3; i++) {
        allocations = 0; refuse = i;
        assert(!vm_channel_create(entry, 1, sizeof(Obj *), CONCURRENCY_TRANSFER_OWNED, array_drop, &error));
        reset(); assert(strstr(error.message, "out of memory"));
    }
    mutex_failure = 0;
    assert(!vm_channel_create(entry, 1, sizeof(Obj *), CONCURRENCY_TRANSFER_OWNED, array_drop, &error));
    reset(); assert(strstr(error.message, "mutex"));
    Obj *queue = vm_channel_create(entry, 1, sizeof(Obj *), CONCURRENCY_TRANSFER_OWNED, array_drop, &error);
    assert(queue);
    allocations = 0; refuse = 0;
    assert(!vm_channel_clone(queue, storage, &error)); reset();
    Obj *source = vm_cancellation_source(entry, &error);
    Obj *token = vm_cancellation_token(source, storage, &error);
    assert(source && token);
    Array *payload = array_new(sizeof(int32_t)); int32_t number = 42;
    assert(payload && !array_push(payload, &number));
    Array *original = payload;
    for (int i = 0; i < 2; i++) {
        if (i == 0) { allocations = 0; refuse = 0; } else mutex_failure = 0;
        assert(!vm_channel_send(queue, storage, &payload, token, false, &error));
        reset(); assert(payload == original && error.message[0]);
    }
    Obj *result = vm_channel_send(queue, storage, &payload, token, false, &error);
    assert(result && !payload); ob_destroy(NULL, DROP_NONE, result);
    payload = array_new(sizeof(int32_t)); assert(payload && !array_push(payload, &number)); original = payload;
    /* A full queue reaches event creation only after result creation. Each
       failure must leave the unsent graph in its original owner slot. */
    for (int i = 0; i < 3; i++) {
        if (i == 0) mutex_failure = 1;
        if (i == 1) condition_failure = 1;
        if (i == 2) wait_failure = 1;
        assert(!vm_channel_send(queue, storage, &payload, token, false, &error));
        reset(); assert(payload == original && error.message[0]);
    }
    ob_destroy(schema, array_drop, (Obj *)payload);
    for (int i = 0; i < 2; i++) {
        if (i == 0) { allocations = 0; refuse = 0; } else mutex_failure = 0;
        assert(!vm_channel_receive(queue, storage, token, false, &error)); reset();
    }
    result = vm_channel_receive(queue, storage, token, false, &error);
    assert(result && !vm_channel_result_take(result, storage, false, &payload, sizeof payload, array_drop, &error));
    assert(*(int32_t *)array_get(payload, 0) == 42);
    ob_destroy(schema, array_drop, (Obj *)payload); ob_destroy(NULL, DROP_NONE, result);
    wait_failure = 1;
    assert(!vm_channel_receive(queue, storage, token, false, &error)); reset();
    /* Failure removed every cancellation registration and queue waiter. */
    assert(!vm_cancellation_request(source, storage, &error));
    assert(!vm_channel_close(queue, storage, &error));
    ob_destroy(NULL, DROP_NONE, token); ob_destroy(NULL, DROP_NONE, source); ob_destroy(NULL, DROP_NONE, queue);
    bytecode_storage_release(storage);
    puts("channel allocation, initialization and wait failures preserve message owners and remove wait registrations");
    return 0;
}

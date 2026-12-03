#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "bytecode/program.h"
#include "core/array.h"
#include "vm/channel.h"
#include "vm/cancellation.h"

int __real_pthread_cond_wait(pthread_cond_t *condition, pthread_mutex_t *mutex);
static _Thread_local pthread_barrier_t *enter_wait;
int __wrap_pthread_cond_wait(pthread_cond_t *condition, pthread_mutex_t *mutex) {
    if (enter_wait) {
        pthread_barrier_t *barrier = enter_wait; enter_wait = NULL;
        pthread_barrier_wait(barrier);
    }
    return __real_pthread_cond_wait(condition, mutex);
}
static VMChannelStatus status(Obj *result, BytecodeStorage *storage) {
    VMError error; VMChannelStatus answer;
    assert(result && !vm_channel_result_status(result, storage, &answer, &error));
    return answer;
}
static int32_t take_int(Obj *result, BytecodeStorage *storage, bool unsent) {
    VMError error; int32_t answer = -1;
    assert(!vm_channel_result_take(result, storage, unsent, &answer, sizeof answer, DROP_NONE, &error));
    assert(vm_channel_result_take(result, storage, unsent, &answer, sizeof answer, DROP_NONE, &error));
    ob_destroy(NULL, DROP_NONE, result);
    return answer;
}
static Obj *send_int(Obj *channel, BytecodeStorage *storage, int32_t value, bool try_only) {
    VMError error;
    Obj *result = vm_channel_send(channel, storage, &value, NULL, try_only, &error);
    if (!result) { fprintf(stderr, "%s\n", error.message); abort(); }
    return result;
}
typedef struct {
    Obj *channel, *token, *result;
    BytecodeStorage *storage;
    pthread_barrier_t *barrier;
    bool send;
    int32_t value;
} Block;
static void *blocked(void *context) {
    Block *work = context;
    enter_wait = work->barrier;
    VMError error;
    work->result = work->send ? vm_channel_send(work->channel, work->storage, &work->value, work->token, false, &error) :
        vm_channel_receive(work->channel, work->storage, work->token, false, &error);
    if (!work->result) { fprintf(stderr, "%s\n", error.message); abort(); }
    ob_destroy(NULL, DROP_NONE, work->channel);
    ob_destroy(NULL, DROP_NONE, work->token);
    return NULL;
}
typedef struct { Obj *channel; BytecodeStorage *storage; pthread_barrier_t *barrier; int64_t total; } Pipeline;
static void *produce(void *context) {
    Pipeline *p = context;
    pthread_barrier_wait(p->barrier);
    for (int32_t i = 0; i < 500; i++) {
        Obj *result = send_int(p->channel, p->storage, i, false);
        assert(status(result, p->storage) == VM_CHANNEL_OK);
        ob_destroy(NULL, DROP_NONE, result);
    }
    VMError error;
    assert(!vm_channel_close(p->channel, p->storage, &error));
    ob_destroy(NULL, DROP_NONE, p->channel);
    return NULL;
}
static void *consume(void *context) {
    Pipeline *p = context;
    pthread_barrier_wait(p->barrier);
    for (;;) {
        VMError error;
        Obj *result = vm_channel_receive(p->channel, p->storage, NULL, false, &error);
        if (status(result, p->storage) == VM_CHANNEL_CLOSED) { ob_destroy(NULL, DROP_NONE, result); break; }
        assert(status(result, p->storage) == VM_CHANNEL_OK);
        p->total += take_int(result, p->storage, false);
    }
    ob_destroy(NULL, DROP_NONE, p->channel);
    return NULL;
}
int main(void) {
    Function *entry = function_new("channel runtime");
    DropSchema *schema = drop_schema_new();
    assert(entry && schema);
    uint32_t array_drop = drop_schema_add(schema, OBJ_ARRAY);
    assert(array_drop != DROP_NONE);
    schema->types[array_drop].stride = sizeof(int32_t);
    entry->schema = schema;
    function_emit(entry, INSTR_ABC(OP_HALT, 0, 0, 0));
    BytecodeStorage *storage = bytecode_storage_create(&entry, 1, 0, schema, NULL);
    assert(storage);
    VMError error;
    assert(!vm_channel_create(entry, 0, 4, 0, DROP_NONE, &error));
    Obj *channel = vm_channel_create(entry, 2, 4, 0, DROP_NONE, &error);
    assert(channel && !vm_channel_clone(channel, NULL, &error));
    Obj *result = vm_channel_receive(channel, storage, NULL, true, &error);
    assert(status(result, storage) == VM_CHANNEL_EMPTY);
    int32_t output;
    assert(vm_channel_result_take(result, storage, false, &output, sizeof output, DROP_NONE, &error));
    ob_destroy(NULL, DROP_NONE, result);
    for (int32_t i = 0; i < 2; i++) {
        result = send_int(channel, storage, i, false);
        assert(status(result, storage) == VM_CHANNEL_OK);
        ob_destroy(NULL, DROP_NONE, result);
    }
    result = send_int(channel, storage, 42, true);
    assert(status(result, storage) == VM_CHANNEL_FULL && take_int(result, storage, true) == 42);
    assert(!vm_channel_close(channel, storage, &error) && !vm_channel_close(channel, storage, &error));
    result = send_int(channel, storage, 99, false);
    assert(status(result, storage) == VM_CHANNEL_CLOSED && take_int(result, storage, true) == 99);
    for (int32_t i = 0; i < 2; i++) {
        result = vm_channel_receive(channel, storage, NULL, false, &error);
        assert(status(result, storage) == VM_CHANNEL_OK && take_int(result, storage, false) == i);
    }
    result = vm_channel_receive(channel, storage, NULL, false, &error);
    assert(status(result, storage) == VM_CHANNEL_CLOSED);
    ob_destroy(NULL, DROP_NONE, result); ob_destroy(NULL, DROP_NONE, channel);
    for (int send = 0; send < 2; send++) for (int cancel = 0; cancel < 2; cancel++) {
        channel = vm_channel_create(entry, 1, 4, 0, DROP_NONE, &error);
        assert(channel);
        if (send) { result = send_int(channel, storage, 1, false); ob_destroy(NULL, DROP_NONE, result); }
        Obj *source = vm_cancellation_source(entry, &error);
        Obj *token = cancel ? vm_cancellation_token(source, storage, &error) : NULL;
        pthread_barrier_t barrier;
        assert(!pthread_barrier_init(&barrier, NULL, 2));
        Block work = {.channel = vm_channel_clone(channel, storage, &error), .token = token,
            .storage = storage, .barrier = &barrier, .send = send != 0, .value = 42};
        assert(source && work.channel);
        pthread_t thread;
        assert(!pthread_create(&thread, NULL, blocked, &work));
        pthread_barrier_wait(&barrier); /* The operation has reached its actual wait. */
        if (cancel) assert(!vm_cancellation_request(source, storage, &error));
        else assert(!vm_channel_close(channel, storage, &error));
        assert(!pthread_join(thread, NULL) && !pthread_barrier_destroy(&barrier));
        assert(status(work.result, storage) == (cancel ? VM_CHANNEL_CANCELLED : VM_CHANNEL_CLOSED));
        if (send) assert(take_int(work.result, storage, true) == 42);
        else ob_destroy(NULL, DROP_NONE, work.result);
        ob_destroy(NULL, DROP_NONE, source); ob_destroy(NULL, DROP_NONE, channel);
    }
    channel = vm_channel_create(entry, 1, 4, 0, DROP_NONE, &error);
    assert(channel);
    pthread_barrier_t barrier;
    assert(!pthread_barrier_init(&barrier, NULL, 3));
    Pipeline producer = {vm_channel_clone(channel, storage, &error), storage, &barrier, 0};
    Pipeline consumer = {vm_channel_clone(channel, storage, &error), storage, &barrier, 0};
    pthread_t writer, reader;
    assert(producer.channel && consumer.channel && !pthread_create(&writer, NULL, produce, &producer));
    assert(!pthread_create(&reader, NULL, consume, &consumer));
    pthread_barrier_wait(&barrier);
    assert(!pthread_join(writer, NULL) && !pthread_join(reader, NULL));
    assert(!pthread_barrier_destroy(&barrier) && consumer.total == 499 * 500 / 2);
    ob_destroy(NULL, DROP_NONE, channel);
    channel = vm_channel_create(entry, 1, sizeof(Obj *), CONCURRENCY_TRANSFER_OWNED, array_drop, &error);
    Array *array = array_new(sizeof(int32_t)); int32_t item = 7;
    assert(channel && array && !array_push(array, &item));
    Array *original = array;
    result = vm_channel_send(channel, storage, &array, NULL, false, &error);
    assert(!array && status(result, storage) == VM_CHANNEL_OK);
    ob_destroy(NULL, DROP_NONE, result);
    result = vm_channel_receive(channel, storage, NULL, false, &error);
    assert(!vm_channel_result_take(result, storage, false, &array, sizeof array, array_drop, &error) && array == original);
    ob_destroy(NULL, DROP_NONE, result); ob_destroy(schema, array_drop, (Obj *)array);
    array = NULL;
    result = vm_channel_send(channel, storage, &array, NULL, false, &error);
    assert(status(result, storage) == VM_CHANNEL_OK); ob_destroy(NULL, DROP_NONE, result);
    result = vm_channel_receive(channel, storage, NULL, false, &error);
    assert(status(result, storage) == VM_CHANNEL_OK);
    array = (Array *)(uintptr_t)1;
    assert(!vm_channel_result_take(result, storage, false, &array, sizeof array, array_drop, &error) && !array);
    ob_destroy(NULL, DROP_NONE, result);
    assert(!vm_channel_close(channel, storage, &error));
    array = array_new(sizeof item); assert(array && !array_push(array, &item)); original = array;
    result = vm_channel_send(channel, storage, &array, NULL, true, &error);
    assert(!array && status(result, storage) == VM_CHANNEL_CLOSED);
    ob_destroy(NULL, DROP_NONE, channel);
    bytecode_storage_release(storage);
    assert(!vm_channel_result_take(result, storage, true, &array, sizeof array, array_drop, &error) && array == original);
    ob_destroy(schema, array_drop, (Obj *)array);
    ob_destroy(NULL, DROP_NONE, result);
    puts("bounded channels preserve FIFO ownership, recover unsent values, drain closure and wake blocked senders/receivers on cancellation");
    return 0;
}

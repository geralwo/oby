#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "bytecode/program.h"
#include "vm/cancellation.h"
#include "vm/worker_internal.h"

void *__real_calloc(size_t count, size_t size);
static _Thread_local size_t refuse = SIZE_MAX, allocations;
void *__wrap_calloc(size_t count, size_t size) {
    return refuse != SIZE_MAX && allocations++ == refuse ? NULL : __real_calloc(count, size);
}
typedef struct { Obj *token; BytecodeStorage *storage; pthread_barrier_t *barrier; int *payload; } Work;
static void *run(void *context) {
    Work *work = context;
    pthread_barrier_wait(work->barrier);
    bool cancelled = false;
    VMError error;
    do { assert(!vm_cancellation_query(work->token, work->storage, &cancelled, &error)); } while (!cancelled);
    assert(*work->payload == 42);
    ob_destroy(NULL, DROP_NONE, work->token);
    return NULL;
}
int main(void) {
    Function *entry = function_new("cancellation runtime");
    DropSchema *schema = drop_schema_new();
    assert(entry && schema);
    uint32_t source_drop = drop_schema_add(schema, OBJ_CANCELLATION_SOURCE);
    uint32_t token_drop = drop_schema_add(schema, OBJ_CANCELLATION_TOKEN);
    assert(source_drop != DROP_NONE && token_drop != DROP_NONE);
    entry->schema = schema;
    function_emit(entry, INSTR_ABC(OP_HALT, 0, 0, 0));
    BytecodeStorage *storage = bytecode_storage_create(&entry, 1, 0, schema, NULL);
    assert(storage);
    VMError error;
    for (size_t i = 0; i < 2; i++) {
        allocations = 0; refuse = i;
        assert(!vm_cancellation_source(entry, &error));
        refuse = SIZE_MAX;
        assert(strstr(error.message, "out of memory"));
    }
    Obj *source = vm_cancellation_source(entry, &error);
    assert(source && !vm_validate_owned_value(entry, &source, sizeof source, CONCURRENCY_TRANSFER_OWNED, source_drop, &error));
    Obj *token = vm_cancellation_token(source, storage, &error);
    Obj *controller = vm_cancellation_clone(source, storage, &error);
    assert(token && controller && !vm_validate_owned_value(entry, &token, sizeof token, CONCURRENCY_TRANSFER_OWNED, token_drop, &error));
    assert(!vm_cancellation_clone(source, NULL, &error));
    assert(!vm_cancellation_token(token, storage, &error));
    assert(vm_cancellation_request(token, storage, &error));
    bool cancelled = true;
    assert(!vm_cancellation_query(token, storage, &cancelled, &error) && !cancelled);
    allocations = 0; refuse = 0;
    assert(!vm_cancellation_token(source, storage, &error));
    refuse = SIZE_MAX;
    assert(strstr(error.message, "out of memory"));
    allocations = 0; refuse = 0;
    assert(!vm_cancellation_clone(token, storage, &error));
    refuse = SIZE_MAX;
    assert(strstr(error.message, "out of memory"));
    enum { COUNT = 6 };
    Work work[COUNT]; pthread_t threads[COUNT]; pthread_barrier_t barrier;
    assert(!pthread_barrier_init(&barrier, NULL, COUNT + 1));
    int payload = 0;
    for (int i = 0; i < COUNT; i++) {
        work[i] = (Work){vm_cancellation_clone(token, storage, &error), storage, &barrier, &payload};
        assert(work[i].token && !pthread_create(&threads[i], NULL, run, &work[i]));
    }
    pthread_barrier_wait(&barrier);
    payload = 42;
    allocations = 0; refuse = 0;
    assert(!vm_cancellation_request(controller, storage, &error));
    assert(!vm_cancellation_request(source, storage, &error));
    assert(!vm_cancellation_query(token, storage, &cancelled, &error) && cancelled);
    refuse = SIZE_MAX;
    assert(!allocations); /* Request/query only use the shared atomic flag. */
    for (int i = 0; i < COUNT; i++) assert(!pthread_join(threads[i], NULL));
    assert(!pthread_barrier_destroy(&barrier));
    bytecode_storage_release(storage);
    ob_destroy(NULL, DROP_NONE, source);
    ob_destroy(NULL, DROP_NONE, controller);
    assert(!vm_cancellation_query(token, storage, &cancelled, &error) && cancelled);
    ob_destroy(NULL, DROP_NONE, token);
    puts("explicit cancellation shares one stop flag, restricts request authority, survives owners/artifacts and publishes to workers");
    return 0;
}

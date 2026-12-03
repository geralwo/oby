#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "bytecode/program.h"
#include "bytecode/image.h"
#include "vm/atomic.h"
#include "vm/worker_internal.h"

void *__real_calloc(size_t count, size_t size);
static _Thread_local size_t refuse = SIZE_MAX, allocations;
void *__wrap_calloc(size_t count, size_t size) {
    return refuse != SIZE_MAX && allocations++ == refuse ? NULL : __real_calloc(count, size);
}
static uint64_t apply(Obj *value, BytecodeStorage *storage, size_t width, VMAtomicOperation operation,
                        uint64_t operand, uint64_t expected, bool *exchanged) {
    uint64_t observed = UINT64_MAX;
    VMError error;
    assert(!vm_atomic_apply(value, storage, width, operation, operand, expected, &observed, exchanged, &error));
    return observed;
}
enum { WORKERS = 6, ITERATIONS = 1000 };
typedef struct {
    Obj *value;
    BytecodeStorage *storage;
    pthread_barrier_t *barrier;
    uint64_t tickets[ITERATIONS];
    bool cas;
} Work;
static void *run(void *context) {
    Work *work = context;
    pthread_barrier_wait(work->barrier);
    for (int i = 0; i < ITERATIONS; i++) {
        uint64_t previous;
        if (work->cas) {
            previous = apply(work->value, work->storage, 8, VM_ATOMIC_LOAD, 0, 0, NULL);
            bool exchanged;
            do {
                previous = apply(work->value, work->storage, 8, VM_ATOMIC_COMPARE_EXCHANGE, previous + 1, previous, &exchanged);
            } while (!exchanged);
        } else previous = apply(work->value, work->storage, 8, VM_ATOMIC_FETCH_ADD, 1, 0, NULL);
        work->tickets[i] = previous;
    }
    ob_destroy(NULL, DROP_NONE, work->value);
    return NULL;
}
typedef struct { Obj *ready; BytecodeStorage *storage; int payload; } Publication;
static void *publish(void *context) {
    Publication *p = context;
    for (int i = 1; i <= ITERATIONS; i++) {
        while (apply(p->ready, p->storage, 1, VM_ATOMIC_LOAD, 0, 0, NULL)) {}
        p->payload = i;
        apply(p->ready, p->storage, 1, VM_ATOMIC_STORE, 1, 0, NULL);
    }
    return NULL;
}
int main(void) {
    Function *entry = function_new("atomic runtime");
    Function *cas_entry = function_new("atomic CAS callable");
    DropSchema *schema = drop_schema_new();
    uint32_t atomic_drop = drop_schema_add(schema, OBJ_ATOMIC);
    assert(entry && cas_entry && schema && atomic_drop != DROP_NONE);
    entry->schema = cas_entry->schema = schema;
    function_emit(entry, INSTR_ABC(OP_HALT, 0, 0, 0));
    cas_entry->param_count = 3; cas_entry->parameter_bytes = 16;
    cas_entry->frame_size = 20; cas_entry->result_bytes = 4;
    function_emit(cas_entry, INSTR_ABCN(OP_ATOMIC_VALUE, 16, 0, 4, VM_ATOMIC_COMPARE_EXCHANGE));
    function_emit(cas_entry, INSTR_ABC(OP_RETURN, 16, 4, 0));
    Instruction invalid = INSTR_ABCN(OP_ATOMIC_VALUE, 0, 0, 3, VM_ATOMIC_LOAD);
    assert(!bytecode_validate(&invalid, 1));
    invalid = INSTR_ABCN(OP_ATOMIC_VALUE, 0, 0, 4, 255);
    assert(!bytecode_validate(&invalid, 1));
    Function *functions[] = {entry, cas_entry};
    BytecodeStorage *storage = bytecode_storage_create(functions, 2, 0, schema, NULL);
    assert(storage);
    VMError error;
    size_t image_size;
    unsigned char *image_bytes = image_write(functions, 2, 0, 0, &image_size);
    Image image;
    assert(image_bytes && image_load(image_bytes, image_size, &image));
    free(image_bytes);
    assert(!vm_atomic_create(entry, 3, 0, &error));
    for (size_t width = 1; width <= 8; width *= 2) {
        uint64_t maximum = width == 8 ? UINT64_MAX : (UINT64_C(1) << (width * 8)) - 1;
        Obj *value = vm_atomic_create(entry, width, maximum, &error);
        assert(value && vm_atomic_valid(value, storage));
        assert(apply(value, storage, width, VM_ATOMIC_FETCH_ADD, 1, 0, NULL) == maximum);
        assert(apply(value, storage, width, VM_ATOMIC_LOAD, 0, 0, NULL) == 0);
        assert(apply(value, storage, width, VM_ATOMIC_FETCH_SUB, 1, 0, NULL) == 0);
        assert(apply(value, storage, width, VM_ATOMIC_EXCHANGE, 42, 0, NULL) == maximum);
        bool exchanged;
        assert(apply(value, storage, width, VM_ATOMIC_COMPARE_EXCHANGE, 99, 41, &exchanged) == 42 && !exchanged);
        assert(apply(value, storage, width, VM_ATOMIC_COMPARE_EXCHANGE, 99, 42, &exchanged) == 42 && exchanged);
        assert(apply(value, storage, width, VM_ATOMIC_LOAD, 0, 0, NULL) == 99);
        apply(value, storage, width, VM_ATOMIC_STORE, maximum + (width == 8 ? 0 : 1), 0, NULL);
        assert(apply(value, storage, width, VM_ATOMIC_LOAD, 0, 0, NULL) == (width == 8 ? maximum : 0));
        assert(vm_atomic_apply(value, storage, width == 8 ? 4 : 8, VM_ATOMIC_LOAD, 0, 0, NULL, NULL, &error));
        assert(!vm_atomic_clone(value, NULL, &error));
        Obj *clone = vm_atomic_clone(value, storage, &error);
        assert(clone && clone != value && !vm_validate_owned_value(entry, &clone, sizeof clone, CONCURRENCY_TRANSFER_OWNED, atomic_drop, &error));
        ob_destroy(NULL, DROP_NONE, value);
        ob_destroy(NULL, DROP_NONE, clone);
    }
    for (size_t i = 0; i < 2; i++) {
        allocations = 0; refuse = i;
        assert(!vm_atomic_create(entry, 4, 7, &error));
        refuse = SIZE_MAX;
        assert(strstr(error.message, "out of memory"));
    }
    Obj *value = vm_atomic_create(entry, 8, 0, &error);
    assert(value);
    assert(!vm_atomic_clone(value, image.storage, &error));
    image_free(&image);
    allocations = 0; refuse = 0;
    assert(!vm_atomic_clone(value, storage, &error));
    assert(apply(value, storage, 8, VM_ATOMIC_FETCH_ADD, 1, 0, NULL) == 0);
    refuse = SIZE_MAX;
    assert(allocations == 1); /* The failed clone allocates; atomic RMW does not. */
    Obj *machine = vm_atomic_create(entry, 4, 5, &error);
    assert(machine);
    VM vm;
    vm_init(&vm, 0, NULL);
    assert(!vm_prepare(&vm, entry, &error));
    unsigned char arguments[16];
    memcpy(arguments, &machine, sizeof machine);
    int32_t expected = 5, desired = 8, observed;
    memcpy(arguments + 8, &expected, sizeof expected);
    memcpy(arguments + 12, &desired, sizeof desired);
    assert(!vm_call(&vm, (Obj *)cas_entry, arguments, sizeof arguments, &observed, sizeof observed, &error) && observed == 5);
    desired = 9; memcpy(arguments + 12, &desired, sizeof desired);
    assert(!vm_call(&vm, (Obj *)cas_entry, arguments, sizeof arguments, &observed, sizeof observed, &error) && observed == 8);
    assert(apply(machine, storage, 4, VM_ATOMIC_LOAD, 0, 0, NULL) == 8);
    assert(vm_close(&vm));
    ob_destroy(NULL, DROP_NONE, machine);
    for (int cas = 0; cas < 2; cas++) {
        apply(value, storage, 8, VM_ATOMIC_STORE, 0, 0, NULL);
        Work work[WORKERS]; pthread_t threads[WORKERS]; pthread_barrier_t barrier;
        assert(!pthread_barrier_init(&barrier, NULL, WORKERS));
        for (int i = 0; i < WORKERS; i++) {
            work[i].value = vm_atomic_clone(value, storage, &error);
            assert(work[i].value);
            work[i].storage = storage; work[i].barrier = &barrier; work[i].cas = cas != 0;
            assert(!pthread_create(&threads[i], NULL, run, &work[i]));
        }
        for (int i = 0; i < WORKERS; i++) assert(!pthread_join(threads[i], NULL));
        assert(!pthread_barrier_destroy(&barrier));
        bool seen[WORKERS * ITERATIONS] = {false};
        for (int i = 0; i < WORKERS; i++) for (int j = 0; j < ITERATIONS; j++) {
            uint64_t ticket = work[i].tickets[j];
            assert(ticket < WORKERS * ITERATIONS && !seen[ticket]); seen[ticket] = true;
        }
        assert(apply(value, storage, 8, VM_ATOMIC_LOAD, 0, 0, NULL) == WORKERS * ITERATIONS);
    }
    Publication publication = {.ready = vm_atomic_create(entry, 1, 0, &error), .storage = storage};
    assert(publication.ready);
    pthread_t producer;
    assert(!pthread_create(&producer, NULL, publish, &publication));
    for (int i = 1; i <= ITERATIONS; i++) {
        while (!apply(publication.ready, storage, 1, VM_ATOMIC_LOAD, 0, 0, NULL)) {}
        assert(publication.payload == i);
        apply(publication.ready, storage, 1, VM_ATOMIC_STORE, 0, 0, NULL);
    }
    assert(!pthread_join(producer, NULL));
    bytecode_storage_release(storage);
    assert(apply(value, storage, 8, VM_ATOMIC_LOAD, 0, 0, NULL) == WORKERS * ITERATIONS);
    ob_destroy(NULL, DROP_NONE, publication.ready);
    ob_destroy(NULL, DROP_NONE, value);
    puts("Atomic integer storage wraps by width, clones safely, linearizes RMW/CAS and publishes memory sequentially consistently");
    return 0;
}

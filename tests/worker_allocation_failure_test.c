#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "bytecode/program.h"
#include "vm/vm.h"
#include "vm/worker.h"
#include "core/array.h"

void *__real_malloc(size_t size);
void *__real_calloc(size_t count, size_t size);
void *__real_realloc(void *pointer, size_t size);
static size_t refuse = SIZE_MAX, allocations;
static bool tracking;
static bool fails(void) { return tracking && allocations++ == refuse; }
void *__wrap_malloc(size_t size) { return fails() ? NULL : __real_malloc(size); }
void *__wrap_calloc(size_t count, size_t size) { return fails() ? NULL : __real_calloc(count, size); }
void *__wrap_realloc(void *pointer, size_t size) { return fails() ? NULL : __real_realloc(pointer, size); }

int main(void) {
    Function *entry = function_new("entry"), *worker = function_new("worker"), *helper = function_new("helper"), *owned = function_new("owned");
    assert(entry && worker && helper && owned);
    function_emit(entry, INSTR_ABC(OP_HALT, 0, 0, 0));
    function_emit(worker, INSTR_ABXN(OP_GETGLOBAL, 0, 0, sizeof(void *)));
    function_emit(worker, INSTR_ABC(OP_HALT, 0, 0, 0));
    function_emit(helper, INSTR_ABC(OP_HALT, 0, 0, 0));
    worker->frame_size = sizeof(void *);
    worker->concurrency.checked = helper->concurrency.checked = true;
    worker->concurrency.globals = malloc(sizeof(FunctionDependency));
    assert(worker->concurrency.globals);
    worker->concurrency.globals[0] = (FunctionDependency){0, helper};
    worker->concurrency.global_count = 1;
    DropSchema *schema = drop_schema_new();
    uint32_t array_drop = drop_schema_add(schema, OBJ_ARRAY);
    assert(array_drop != DROP_NONE);
    schema->types[array_drop].stride = sizeof(int32_t);
    owned->schema = entry->schema = worker->schema = helper->schema = schema;
    owned->concurrency.checked = true;
    owned->param_count = 1; owned->parameter_bytes = owned->frame_size = sizeof(void *);
    owned->concurrency.parameters = calloc(1, sizeof(FunctionParameter));
    assert(owned->concurrency.parameters);
    owned->concurrency.parameters[0] = (FunctionParameter){.size = sizeof(void *), .transfer = CONCURRENCY_TRANSFER_OWNED,
        .loans = CONCURRENCY_PARAMETER_READ, .drop = array_drop, .borrow_drop = DROP_NONE};
    function_emit(owned, INSTR_ABC(OP_HALT, 0, 0, 0));
    Function *functions[] = {entry, worker, helper, owned};
    BytecodeStorage *storage = bytecode_storage_create(functions, 4, sizeof(void *), schema, NULL);
    assert(storage);
    VM vm;
    VMError error;
    vm_init(&vm, sizeof(void *), NULL);
    tracking = true; allocations = 0;
    assert(!vm_prepare_worker(&vm, entry, worker, &error));
    tracking = false;
    size_t mandatory = allocations;
    assert(mandatory >= 4 && vm_close(&vm));
    size_t rejected = 0;
    for (size_t i = 0; i < mandatory; i++) {
        vm_init(&vm, sizeof(void *), NULL);
        memset(vm.globals, 0xa5, vm.global_size);
        tracking = true; allocations = 0; refuse = i;
        int status = vm_prepare_worker(&vm, entry, worker, &error);
        tracking = false; refuse = SIZE_MAX;
        if (status) {
            rejected++;
            assert(error.message[0]);
            assert(!vm.program && !vm.worker && !vm.storage && !vm.schema && !vm.root_ran);
            for (size_t j = 0; j < vm.global_size; j++) assert(vm.globals[j] == 0xa5);
            assert(!vm_prepare_worker(&vm, entry, worker, &error));
        }
        /* Debug poison bookkeeping can fail after a successful transaction. */
        Function *seeded;
        memcpy(&seeded, vm.globals, sizeof seeded);
        assert(seeded == helper && vm_close(&vm));
    }
    assert(rejected >= 4);
    int32_t number = 42;
    Array *array = array_new(sizeof number);
    assert(array && !array_push(array, &number));
    void *inputs[] = {&array};
    Obj *callable = (Obj *)owned;
    tracking = true; allocations = 0;
    VMWorkerTask *task = vm_worker_task_create(entry, &callable, inputs, 1, &error);
    tracking = false;
    size_t transaction_allocations = allocations;
    assert(task && !array && vm_worker_task_close(task));
    size_t rolled_back = 0;
    for (size_t i = 0; i < transaction_allocations; i++) {
        array = array_new(sizeof number);
        assert(array && !array_push(array, &number));
        Array *original = array;
        tracking = true; allocations = 0; refuse = i;
        task = vm_worker_task_create(entry, &callable, inputs, 1, &error);
        tracking = false; refuse = SIZE_MAX;
        if (!task) {
            rolled_back++;
            assert(error.message[0] && array == original && *(int32_t *)array->buffer == 42 && callable == (Obj *)owned);
            task = vm_worker_task_create(entry, &callable, inputs, 1, &error);
        }
        assert(task && !array && vm_worker_task_close(task));
    }
    assert(rolled_back >= 8);
    /* Entry rejection after commit still belongs to the task, even for a move
       parameter: ownership has not yet reached an executing VM frame. */
    array = array_new(sizeof number);
    assert(array && !array_push(array, &number));
    owned->concurrency.parameters[0].moves = true;
    task = vm_worker_task_create(entry, &callable, inputs, 1, &error);
    assert(task && !array);
    owned->frame_size = 70000;
    assert(vm_worker_task_run(task, &error));
    owned->frame_size = sizeof(void *);
    assert(!vm_worker_task_take_result(task) && vm_worker_task_close(task));
    bytecode_storage_release(storage);
    puts("worker admission and ownership transaction allocation failures preserve sources and permit a clean retry");
    return 0;
}

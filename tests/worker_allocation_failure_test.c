#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "bytecode/program.h"
#include "vm/vm.h"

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
    Function *entry = function_new("entry"), *worker = function_new("worker"), *helper = function_new("helper");
    assert(entry && worker && helper);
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
    entry->schema = worker->schema = helper->schema = schema;
    Function *functions[] = {entry, worker, helper};
    BytecodeStorage *storage = bytecode_storage_create(functions, 3, sizeof(void *), schema, NULL);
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
    bytecode_storage_release(storage);
    puts("worker admission allocation failures preserve VM state and permit a clean retry");
    return 0;
}

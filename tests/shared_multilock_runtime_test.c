#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <pthread.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "backend/bytecode.h"
#include "compiler/frontend.h"
#include "bytecode/image.h"
#include "native/native.h"
#include "vm/shared.h"

void *__real_malloc(size_t size);
int __real_pthread_mutex_lock(pthread_mutex_t *mutex);
static _Thread_local size_t refuse = SIZE_MAX, allocations, refuse_lock = SIZE_MAX, lock_calls;
void *__wrap_malloc(size_t size) { return refuse != SIZE_MAX && allocations++ == refuse ? NULL : __real_malloc(size); }
int __wrap_pthread_mutex_lock(pthread_mutex_t *mutex) {
    return refuse_lock != SIZE_MAX && lock_calls++ == refuse_lock ? EAGAIN : __real_pthread_mutex_lock(mutex);
}
static Function *find(Image *image, const char *name) {
    for (size_t i = 0; i < image->count; i++)
        if (image->functions[i]->name && !strcmp(image->functions[i]->name, name)) return image->functions[i];
    abort();
}
typedef struct { VM vm; Obj *values[2]; Function *operation; pthread_barrier_t *barrier; } Work;
static void *run(void *context) {
    Work *work = context;
    pthread_barrier_wait(work->barrier);
    for (int i = 0; i < 300; i++) {
        int32_t result;
        VMError error;
        if (vm_shared_with_locks(&work->vm, work->values, 2, (Obj *)work->operation, &result, sizeof result, &error)) {
            fprintf(stderr, "%s\n", error.message); abort();
        }
    }
    ob_destroy(NULL, DROP_NONE, work->values[0]);
    ob_destroy(NULL, DROP_NONE, work->values[1]);
    assert(vm_close(&work->vm));
    return NULL;
}
static int32_t read_sum(VM *vm, Obj **values, Function *operation) {
    int32_t result = -1;
    VMError error;
    assert(!vm_shared_with_locks(vm, values, 2, (Obj *)operation, &result, sizeof result, &error));
    return result;
}
int main(void) {
    Frontend frontend;
    frontend_init(&frontend); frontend.natives = native_catalog();
    assert(frontend_run(&frontend, "multi-lock-runtime.oby", strdup(
        "bump := (ref<int> first, ref<int> second) -> int { first += 1; second += 1; return first + second }\n"
        "sum := (ref<int> first, ref<int> second) -> int { return first + second }\n"
        "order := (ref<int> first, ref<int> second) -> int { return first * 100 + second }\n"
        "three := (ref<int> a, ref<int> b, ref<int> c) -> int { a += 1; b += 10; c += 100; return a + b + c }\n"
        "collect := (ref<int> a, ref<int> b) -> int[] { return [a + 0, b + 0] }\n"
        "mixed := (ref<int> a, ref<float> b) -> float { a += 1; b += 0.5; return a + b }\n"
        "wide := (ref<int> a, ref<int64> b) -> int64 { return a + b }\n"
        "bad_index := (ref<int[]> a, ref<int> b) -> int { b += 1; return a[10] }\n"
        "read_array := (ref<int[]> a) -> int { return a[0] }\n"
        "read_int := (ref<int> value) -> int { return value }\n"
        "work := (Shared<int> a, Shared<int> b, int n) { for (i := 0; i < n; i += 1) { Shared::with_locks(a, b, bump) } }\n"
        "jobs := () -> int { a := Shared<int>(0); b := Shared<int>(0); first := Thread::spawn(a.clone(), b.clone(), 100, work); second := Thread::spawn(b.clone(), a.clone(), 100, work); first.join(); second.join(); return Shared::with_locks(a, b, sum) }\n")));
    BytecodeProgram *program = bytecode_generate(&frontend.sema, &frontend.arena);
    assert(program);
    size_t size;
    unsigned char *bytes = image_write(program->functions->buffer, program->functions->length, 0, program->global_size, &size);
    Image image;
    assert(bytes && image_load(bytes, size, &image));
    free(bytes); frontend_free(&frontend); bytecode_program_free(program);
    VM vm;
    vm_init(&vm, image.global_size, native_host());
    assert(!vm_run(&vm, image.entry));
    VMError error;
    int32_t result = -1, a = 0, b = 10;
    assert(!vm_call(&vm, (Obj *)find(&image, "jobs"), NULL, 0, &result, sizeof result, &error) && result == 400);
    Function *bump = find(&image, "bump"), *sum = find(&image, "sum");
    assert(function_scoped_borrows_valid(bump, 2) && !function_scoped_borrow_valid(bump));
    Obj *values[2] = {
        vm_shared_create(bump, &a, sizeof a, 0, DROP_NONE, &error),
        vm_shared_create(bump, &b, sizeof b, 0, DROP_NONE, &error)
    };
    assert(values[0] && values[1]);
    assert(read_sum(&vm, values, find(&image, "order")) == 10);
    Obj *reverse[2] = {values[1], values[0]};
    assert(read_sum(&vm, reverse, find(&image, "order")) == 1000);
    assert(vm_shared_with_locks(&vm, values, 2, (Obj *)bump, &result, 0, &error));
    assert(read_sum(&vm, values, sum) == 10);
    size_t failures = 0;
    int32_t expected = 10;
    for (size_t i = 0; i < 16; i++) {
        allocations = 0; refuse = i;
        int status = vm_shared_with_locks(&vm, values, 2, (Obj *)bump, &result, sizeof result, &error);
        refuse = SIZE_MAX;
        if (status) { assert(strstr(error.message, "out of memory")); failures++; }
        else expected += 2;
        assert(read_sum(&vm, values, sum) == expected);
    }
    assert(failures >= 3);
    for (size_t i = 0; i < 2; i++) {
        lock_calls = 0; refuse_lock = i;
        assert(vm_shared_with_locks(&vm, values, 2, (Obj *)bump, &result, sizeof result, &error));
        refuse_lock = SIZE_MAX;
        assert(strstr(error.message, "acquire") && read_sum(&vm, values, sum) == expected);
    }
    assert(vm_shared_with_locks(&vm, values, 2, (Obj *)find(&image, "wide"), &result, sizeof result, &error));
    assert(strstr(error.message, "layout mismatch"));
    assert(read_sum(&vm, values, sum) == expected);
    Obj *alias = vm_shared_clone(values[0], vm.storage, &error);
    Obj *duplicates[3] = {values[0], alias, values[0]};
    int32_t before;
    assert(!vm_shared_with_lock(&vm, values[0], (Obj *)find(&image, "read_int"), &before, sizeof before, &error));
    assert(!vm_shared_with_locks(&vm, duplicates, 3, (Obj *)find(&image, "three"), &result, sizeof result, &error));
    assert(result == (before + 111) * 3);
    expected += 111;
    ob_destroy(NULL, DROP_NONE, alias);
    Array *array = array_new(sizeof a);
    assert(array && !array_push(array, &a));
    uint32_t array_drop = find(&image, "bad_index")->concurrency.parameters[0].borrow_drop;
    Obj *array_shared = vm_shared_create(bump, &array, sizeof array, CONCURRENCY_TRANSFER_OWNED, array_drop, &error);
    assert(array_shared && !array);
    Obj *bad_inputs[2] = {array_shared, values[1]};
    assert(vm_shared_with_locks(&vm, bad_inputs, 2, (Obj *)find(&image, "bad_index"), &result, sizeof result, &error));
    assert(error.message[0] && strstr(error.trace, "bad_index"));
    expected++; /* Writes before an error remain visible; every mutex is released. */
    assert(read_sum(&vm, values, sum) == expected);
    assert(!vm_shared_with_lock(&vm, array_shared, (Obj *)find(&image, "read_array"), &result, sizeof result, &error) && result == 0);
    enum { COUNT = 6 };
    Work work[COUNT]; pthread_t threads[COUNT]; pthread_barrier_t barrier;
    assert(!pthread_barrier_init(&barrier, NULL, COUNT));
    for (int i = 0; i < COUNT; i++) {
        vm_init(&work[i].vm, image.global_size, native_host());
        assert(!vm_prepare(&work[i].vm, image.entry, &error));
        work[i].values[0] = vm_shared_clone(values[i % 2], vm.storage, &error);
        work[i].values[1] = vm_shared_clone(values[1 - i % 2], vm.storage, &error);
        assert(work[i].values[0] && work[i].values[1]);
        work[i].operation = bump; work[i].barrier = &barrier;
        assert(!pthread_create(&threads[i], NULL, run, &work[i]));
    }
    for (int i = 0; i < COUNT; i++) assert(!pthread_join(threads[i], NULL));
    assert(!pthread_barrier_destroy(&barrier));
    assert(read_sum(&vm, values, sum) == expected + COUNT * 600);
    Array *owned_result = NULL;
    assert(!vm_shared_with_locks(&vm, values, 2, (Obj *)find(&image, "collect"), &owned_result, sizeof owned_result, &error));
    uint32_t result_drop = find(&image, "collect")->result_drop;
    const DropSchema *schema = vm.schema;
    image_free(&image);
    ob_destroy(schema, result_drop, (Obj *)owned_result);
    assert(vm_close(&vm));
    ob_destroy(NULL, DROP_NONE, array_shared);
    ob_destroy(NULL, DROP_NONE, values[0]);
    ob_destroy(NULL, DROP_NONE, values[1]);
    puts("multiple Shared locks preserve argument order, deduplicate controls, avoid reversed-order deadlocks and unwind failures");
    return 0;
}

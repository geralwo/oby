#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "backend/bytecode.h"
#include "compiler/frontend.h"
#include "bytecode/image.h"
#include "native/native.h"
#include "vm/shared.h"
#include "vm/worker_internal.h"

static Function *find(Image *image, const char *name) {
    for (size_t i = 0; i < image->count; i++)
        if (image->functions[i]->name && !strcmp(image->functions[i]->name, name)) return image->functions[i];
    abort();
}
typedef struct { VM vm; Obj *shared; Function *operation; pthread_barrier_t *barrier; } Work;
static void *run(void *context) {
    Work *work = context;
    pthread_barrier_wait(work->barrier);
    for (int i = 0; i < 500; i++) {
        int32_t result;
        VMError error;
        if (vm_shared_with_lock(&work->vm, work->shared, (Obj *)work->operation, &result, sizeof result, &error)) {
            fprintf(stderr, "%s\n", error.message); abort();
        }
        assert(result > 0);
    }
    ob_destroy(NULL, DROP_NONE, work->shared);
    assert(vm_close(&work->vm));
    return NULL;
}
int main(void) {
    Frontend frontend;
    frontend_init(&frontend); frontend.natives = native_catalog();
    assert(frontend_run(&frontend, "shared-runtime.oby", strdup(
        "increment := (ref<int> value) -> int { value += 1; return value }\n"
        "read := (ref<int> value) -> int { return value }\n"
        "work := (Shared<int> shared, int n) { for (i := 0; i < n; i += 1) { shared.with_lock(increment) } }\n"
        "run_jobs := () -> int { shared := Shared<int>(0); a := Thread::spawn(shared.clone(), 100, work); b := Thread::spawn(shared.clone(), 100, work); a.join(); b.join(); return shared.with_lock(read) }\n"
        "increment_array := (ref<int[]> values) -> int { values[0] += 1; return values[0] }\n"
        "bad_index := (ref<int[]> values) -> int { return values[10] }\n"
        "text := (ref<int> value) -> String { return \"number ${value}\" }\n"
        "fresh := (ref<int> value) -> int[] { return [value + 0, value + 1] }\n"
        "view := (ref<int[]> values) -> ref<int> { return values[0] }\n"
        "resize := (ref<int[]> values) { values.push(42) }\n"
        "ref<int> outside = null\n"
        "unrelated := (ref<int> value) -> int { return $outside + value }\n"
        "helper := (ref<int> value) -> int { return $outside + value }\n"
        "indirect_bad := (ref<int> value) -> int { return helper(value) }\n")));
    BytecodeProgram *program = bytecode_generate(&frontend.sema, &frontend.arena);
    assert(program);
    size_t size;
    unsigned char *bytes = image_write(program->functions->buffer, program->functions->length, 0, program->global_size, &size);
    Image image;
    assert(bytes && image_load(bytes, size, &image));
    free(bytes); frontend_free(&frontend); bytecode_program_free(program);
    Function *increment = find(&image, "increment"), *increment_array = find(&image, "increment_array");
    assert(function_scoped_borrow_valid(increment) && function_scoped_borrow_valid(increment_array));
    assert(increment->concurrency.parameters[0].borrow_indirect);
    assert(!increment_array->concurrency.parameters[0].borrow_indirect);
    const char *unsafe[] = {"view", "resize", "unrelated", "indirect_bad"};
    for (size_t i = 0; i < sizeof unsafe / sizeof *unsafe; i++)
        assert(!function_scoped_borrow_valid(find(&image, unsafe[i])));
    uint32_t shared_drop = drop_schema_add(image.schema, OBJ_SHARED);
    assert(shared_drop != DROP_NONE);
    VM vm;
    vm_init(&vm, image.global_size, native_host());
    VMError error;
    assert(!vm_run(&vm, image.entry));
    int32_t initial = 0, result = -1;
    assert(!vm_call(&vm, (Obj *)find(&image, "run_jobs"), NULL, 0, &result, sizeof result, &error) && result == 200);
    Obj *shared = vm_shared_create(increment, &initial, sizeof initial, 0, DROP_NONE, &error);
    assert(shared && initial == 0);
    assert(!vm_shared_with_lock(&vm, shared, (Obj *)increment, &result, sizeof result, &error) && result == 1);
    assert(!vm_shared_clone(shared, NULL, &error) && strstr(error.message, "matching"));
    assert(vm_shared_with_lock(&vm, shared, (Obj *)increment_array, &result, sizeof result, &error));
    assert(strstr(error.message, "layout mismatch"));
    for (size_t i = 2; i < sizeof unsafe / sizeof *unsafe; i++) {
        assert(vm_shared_with_lock(&vm, shared, (Obj *)find(&image, unsafe[i]), &result, sizeof result, &error));
        assert(strstr(error.message, "scoped-borrow contract"));
    }
    String *text = NULL;
    assert(!vm_shared_with_lock(&vm, shared, (Obj *)find(&image, "text"), &text, sizeof text, &error));
    assert(text && !strcmp(string_data(text), "number 1"));
    ob_destroy(vm.schema, find(&image, "text")->result_drop, (Obj *)text);
    Array *fresh = NULL;
    assert(!vm_shared_with_lock(&vm, shared, (Obj *)find(&image, "fresh"), &fresh, sizeof fresh, &error));
    assert(fresh && fresh->length == 2 && *(int32_t *)fresh->buffer == 1);
    ob_destroy(vm.schema, find(&image, "fresh")->result_drop, (Obj *)fresh);
    Array *values = array_new(sizeof(int32_t));
    assert(values && !array_push(values, &initial));
    uint32_t array_drop = increment_array->concurrency.parameters[0].borrow_drop;
    Obj *array_shared = vm_shared_create(increment_array, &values, sizeof values, CONCURRENCY_TRANSFER_OWNED, array_drop, &error);
    assert(array_shared && !values);
    assert(vm_shared_with_lock(&vm, array_shared, (Obj *)find(&image, "bad_index"), &result, sizeof result, &error));
    assert(error.message[0] && strstr(error.trace, "bad_index"));
    /* Callback failure has unwound and unlocked: the next operation succeeds. */
    assert(!vm_shared_with_lock(&vm, array_shared, (Obj *)increment_array, &result, sizeof result, &error) && result == 1);
    enum { COUNT = 6 };
    Work work[COUNT]; pthread_t threads[COUNT]; pthread_barrier_t barrier;
    assert(!pthread_barrier_init(&barrier, NULL, COUNT));
    for (int i = 0; i < COUNT; i++) {
        vm_init(&work[i].vm, image.global_size, native_host());
        assert(!vm_prepare(&work[i].vm, image.entry, &error));
        work[i].shared = vm_shared_clone(shared, vm.storage, &error);
        assert(work[i].shared && work[i].shared != shared);
        work[i].operation = increment; work[i].barrier = &barrier;
        assert(!pthread_create(&threads[i], NULL, run, &work[i]));
    }
    for (int i = 0; i < COUNT; i++) assert(!pthread_join(threads[i], NULL));
    assert(!pthread_barrier_destroy(&barrier));
    assert(!vm_shared_with_lock(&vm, shared, (Obj *)find(&image, "read"), &result, sizeof result, &error));
    assert(result == 1 + COUNT * 500);
    /* A Shared wrapper is a transferable owner leaf; a clone may protect the
       same control, but one owner wrapper cannot appear twice in a graph. */
    Obj *nested_source = vm_shared_clone(shared, vm.storage, &error);
    Obj *nested = vm_shared_create(increment, &nested_source, sizeof nested_source, CONCURRENCY_TRANSFER_OWNED, shared_drop, &error);
    assert(nested && !nested_source);
    Obj *survivor = vm_shared_clone(shared, vm.storage, &error);
    image_free(&image);
    assert(vm_close(&vm));
    ob_destroy(NULL, DROP_NONE, nested);
    ob_destroy(NULL, DROP_NONE, array_shared);
    ob_destroy(NULL, DROP_NONE, shared);
    ob_destroy(NULL, DROP_NONE, survivor);
    puts("Shared serializes protected callbacks, returns independent results, unlocks failures and retains nested owners/artifacts");
    return 0;
}

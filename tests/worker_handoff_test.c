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
#include "vm/worker.h"

static Function *find(BytecodeProgram *p, const char *name) {
    for (size_t i = 0; i < p->functions->length; i++) {
        Function *fn = *(Function **)array_get(p->functions, i);
        if (fn->name && !strcmp(fn->name, name)) return fn;
    }
    abort();
}
static Array *data(int32_t value) {
    Array *array = array_new(sizeof value);
    assert(array && !array_push(array, &value));
    return array;
}
static VMWorkerTask *create(BytecodeProgram *p, const char *name, void *const *inputs, size_t count) {
    Obj *fn = (Obj *)find(p, name);
    VMError error;
    VMWorkerTask *task = vm_worker_task_create(p->main, &fn, inputs, count, &error);
    if (!task) fprintf(stderr, "%s: %s\n", name, error.message);
    assert(task && fn);
    return task;
}
static void refuses(BytecodeProgram *p, const char *name, void *const *inputs, size_t count, const char *reason) {
    Obj *fn = (Obj *)find(p, name);
    VMError error;
    assert(!vm_worker_task_create(p->main, &fn, inputs, count, &error));
    if (!strstr(error.message, reason)) { fprintf(stderr, "expected %s, got %s\n", reason, error.message); abort(); }
    assert(fn == (Obj *)find(p, name));
}
static VMWorkerResult *finish(VMWorkerTask *task) {
    VMError error;
    assert(!vm_worker_task_take_result(task));
    if (vm_worker_task_run(task, &error)) { fprintf(stderr, "%s\n", error.message); abort(); }
    assert(vm_worker_task_run(task, &error));
    VMWorkerResult *result = vm_worker_task_take_result(task);
    assert(result && !vm_worker_task_take_result(task));
    assert(vm_worker_task_close(task));
    return result;
}
static void *run(void *task) {
    VMError error;
    assert(!vm_worker_task_run(task, &error));
    return NULL;
}
int main(void) {
    Frontend frontend;
    frontend_init(&frontend); frontend.natives = native_catalog();
    assert(frontend_run(&frontend, "handoff-runtime.oby", strdup(
        "read := (int[] values) -> int { values[0] += 1; return values[0] }\n"
        "consume := (move int[] values) -> int[] { values[0] += 2; return move values }\n"
        "unaligned := (byte tag, move int[] values) -> int[] { values[0] += int(tag); return move values }\n"
        "pair := (int[] first, int[] second) -> int { return first.length + second.length }\n"
        "type Row = int[]\nnested := (Row[] rows, int[] values) -> int { return rows.length + values.length }\n"
        "bytes := (byte[] values) -> int { return values.length }\n"
        "text := (String value) -> int { return value.length }\n"
        "fresh := () -> int[] { return [7, 8] }\n"
        "constant_result := () -> String { return \"artifact constant\" }\n"
        "fail := (move int[] values) -> int { return values[10] }\n"
        "fail_read := (int[] values) -> int { return values[10] }\n"
        "capture := (move int[] values) -> () -> int[] { return () [move values] -> int[] { return move values } }\n"
        "bad_capture := (int[] values) -> () -> int { return () -> int { return values.length } }\n"
        "fail_capture := (move int[] values) -> () -> int { return () [move values] -> int { return values[10] } }\n")));
    BytecodeProgram *p = bytecode_generate(&frontend.sema, &frontend.arena);
    assert(p);
    size_t image_size;
    unsigned char *image_bytes = image_write(p->functions->buffer, p->functions->length, 0, p->global_size, &image_size);
    Image image;
    assert(image_bytes && image_load(image_bytes, image_size, &image));
    free(image_bytes); frontend_free(&frontend); bytecode_program_free(p);
    BytecodeProgram loaded = {.main = image.entry, .global_size = image.global_size,
        .schema = image.schema, .imports = image.imports, .storage = image.storage, .functions = array_new(sizeof(Function *))};
    assert(loaded.functions);
    for (size_t i = 0; i < image.count; i++) assert(!array_push(loaded.functions, &image.functions[i]));
    p = &loaded;
    Function *restricted = find(p, "fresh");
    restricted->concurrency.effects = restricted->concurrency.capture_effects = CONCURRENCY_MAIN_THREAD;
    refuses(p, "fresh", NULL, 0, "unverified");
    restricted->concurrency.effects = restricted->concurrency.capture_effects = 0;
    Array *values = data(40);
    void *inputs[] = {&values};
    VMWorkerTask *task = create(p, "read", inputs, 1);
    assert(!values);
    VMWorkerResult *result = finish(task);
    int32_t number;
    assert(vm_worker_result_size(result) == sizeof number);
    memcpy(&number, vm_worker_result_data(result), sizeof number);
    assert(number == 41);
    vm_worker_result_release(result);
    unsigned char packed[sizeof(Array *) + 1], tag = 2;
    values = data(40);
    memcpy(packed + 1, &values, sizeof values);
    void *unaligned[] = {&tag, packed + 1};
    task = create(p, "unaligned", unaligned, 2);
    values = NULL;
    for (size_t i = 1; i < sizeof packed; i++) assert(!packed[i]);
    result = finish(task);
    Array *packed_result;
    memcpy(&packed_result, vm_worker_result_data(result), sizeof packed_result);
    assert(*(int32_t *)packed_result->buffer == 42 && tag == 2);
    vm_worker_result_release(result);
    values = data(40);
    task = create(p, "consume", inputs, 1);
    assert(!values);
    result = finish(task);
    Array *returned;
    memcpy(&returned, vm_worker_result_data(result), sizeof returned);
    assert(returned->length == 1 && *(int32_t *)returned->buffer == 42);
    vm_worker_result_release(result);
    values = data(1);
    task = create(p, "consume", inputs, 1);
    assert(!values && vm_worker_task_close(task)); /* cancel committed input */
    task = create(p, "fresh", NULL, 0);
    VMError untaken_error;
    assert(!vm_worker_task_run(task, &untaken_error) && vm_worker_task_close(task));
    values = data(1);
    Array *alias = values;
    void *pair[] = {&values, &alias};
    refuses(p, "pair", pair, 2, "overlapping ownership");
    assert(values == alias);
    array_destroy(values);
    values = data(3);
    Array *rows = array_new(sizeof values);
    assert(rows && !array_push(rows, &values));
    void *nested[] = {&rows, &values};
    refuses(p, "nested", nested, 2, "overlapping ownership");
    assert(rows && values);
    ob_destroy(p->schema, find(p, "nested")->concurrency.parameters[0].drop, (Obj *)rows);
    Arena arena;
    arena_init(&arena); ob_set_arena(&arena);
    values = data(3);
    ob_set_arena(NULL);
    refuses(p, "read", inputs, 1, "borrowed, arena or scratch");
    arena_free(&arena);
    String *string = string_new("view");
    Array *view = &string->view;
    void *views[] = {&view};
    refuses(p, "bytes", views, 1, "borrowed, arena or scratch");
    assert(view == &string->view);
    string_free(string);
    string = string_new("foreign constant"); string_mark_const(string);
    void *strings[] = {&string};
    refuses(p, "text", strings, 1, "different artifact");
    string_free(string);
    values = data(1);
    for (size_t i = 0; i < 2; i++) {
        task = create(p, i ? "fail_read" : "fail", inputs, 1);
        VMError error;
        assert(!values && vm_worker_task_run(task, &error));
        assert(error.message[0] && !vm_worker_task_take_result(task));
        assert(vm_worker_task_close(task));
        if (!i) values = data(1);
    }
    VM parent;
    vm_init(&parent, p->global_size, native_host());
    assert(!vm_run(&parent, p->main));
    VMError error;
    Obj *closure;
    values = data(9);
    assert(!vm_call(&parent, (Obj *)find(p, "capture"), &values, sizeof values, &closure, sizeof closure, &error));
    values = NULL; /* ordinary host vm_call consumed its move parameter */
    task = vm_worker_task_create(p->main, &closure, NULL, 0, &error);
    assert(task && !closure);
    result = finish(task);
    memcpy(&returned, vm_worker_result_data(result), sizeof returned);
    assert(*(int32_t *)returned->buffer == 9);
    vm_worker_result_release(result);
    values = data(5);
    assert(!vm_call(&parent, (Obj *)find(p, "bad_capture"), &values, sizeof values, &closure, sizeof closure, &error));
    assert(!vm_worker_task_create(p->main, &closure, NULL, 0, &error));
    assert(closure && strstr(error.message, "explicit move"));
    closure_free((Closure *)closure); array_destroy(values);
    values = data(3);
    assert(!vm_call(&parent, (Obj *)find(p, "fail_capture"), &values, sizeof values, &closure, sizeof closure, &error));
    values = NULL;
    task = vm_worker_task_create(p->main, &closure, NULL, 0, &error);
    assert(task && !closure && vm_worker_task_run(task, &error));
    assert(!vm_worker_task_take_result(task) && vm_worker_task_close(task));
    VMWorkerTask *first = create(p, "fresh", NULL, 0), *second = create(p, "constant_result", NULL, 0);
    assert(vm_close(&parent));
    array_destroy(loaded.functions); image_free(&image);
    pthread_t left, right;
    assert(!pthread_create(&left, NULL, run, first)); assert(!pthread_create(&right, NULL, run, second));
    pthread_join(left, NULL); pthread_join(right, NULL);
    VMWorkerResult *a = vm_worker_task_take_result(first), *b = vm_worker_task_take_result(second);
    assert(a && b && vm_worker_task_close(first) && vm_worker_task_close(second));
    memcpy(&returned, vm_worker_result_data(a), sizeof returned);
    assert(returned->length == 2 && *(int32_t *)returned->buffer == 7);
    memcpy(&string, vm_worker_result_data(b), sizeof string);
    assert(!strcmp(string_data(string), "artifact constant"));
    vm_worker_result_release(a); vm_worker_result_release(b);
    puts("owned worker tasks commit once, cancel/unwind inputs and moved captures, and pin independently owned results");
    return 0;
}

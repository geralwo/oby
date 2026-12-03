#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "backend/bytecode.h"
#include "compiler/frontend.h"
#include "bytecode/image.h"
#include "native/native.h"
#include "vm/thread.h"

void *__real_calloc(size_t count, size_t size);
void *__real_malloc(size_t size);
int __real_pthread_mutex_init(pthread_mutex_t *mutex, const pthread_mutexattr_t *attributes);
int __real_pthread_join(pthread_t thread, void **result);
static _Thread_local bool fail_calloc, fail_malloc, fail_mutex, fail_join;
int __wrap_pthread_mutex_init(pthread_mutex_t *mutex, const pthread_mutexattr_t *attributes) {
    if (fail_mutex) { fail_mutex = false; return ENOMEM; }
    return __real_pthread_mutex_init(mutex, attributes);
}
int __wrap_pthread_join(pthread_t thread, void **result) {
    if (fail_join) { fail_join = false; return EINVAL; }
    return __real_pthread_join(thread, result);
}
void *__wrap_calloc(size_t count, size_t size) {
    if (fail_calloc) { fail_calloc = false; return NULL; }
    return __real_calloc(count, size);
}
void *__wrap_malloc(size_t size) {
    if (fail_malloc) { fail_malloc = false; return NULL; }
    return __real_malloc(size);
}
static Function *find(Image *image, const char *name) {
    for (size_t i = 0; i < image->count; i++)
        if (image->functions[i]->name && !strcmp(image->functions[i]->name, name)) return image->functions[i];
    abort();
}
static Obj *start(Image *image, const char *name) {
    Obj *worker = (Obj *)find(image, name);
    VMError error;
    Obj *thread = vm_thread_start(image->entry, &worker, NULL, 0, &error);
    if (!thread) fprintf(stderr, "%s\n", error.message);
    assert(thread);
    return thread;
}
static Obj *outcome(Image *image, const char *name, Obj **thread) {
    *thread = start(image, name);
    Function *fn = find(image, name);
    VMError error;
    Obj *result = vm_thread_join_result(*thread, image->storage, fn->result_bytes, fn->result_drop, &error);
    assert(result);
    return result;
}
static void release(Obj *value) { ob_destroy(NULL, DROP_NONE, value); }
static void rejects(const char *source, const char *reason) {
    Frontend f;
    frontend_init(&f); f.natives = native_catalog(); diag_set_capture(&f.diag, true);
    bool ok = frontend_run(&f, "outcome-invalid.oby", strdup(source)), found = false;
    for (size_t i = 0; i < array_length(f.diag.entries); i++)
        if (strstr(((DiagEntry *)array_get(f.diag.entries, i))->message, reason)) found = true;
    if (ok || !found) {
        fprintf(stderr, "expected %s in %s\n", reason, source);
        for (size_t i = 0; i < array_length(f.diag.entries); i++) fprintf(stderr, "%s\n", ((DiagEntry *)array_get(f.diag.entries, i))->message);
        abort();
    }
    frontend_free(&f);
}
int main(void) {
    rejects("ThreadOutcome<int> value = {}", "only be created");
    rejects("type Fake<T> extends ThreadOutcome<T> = {}\nFake<int> value = {}", "cannot inherit");
    rejects("__thread_join_result(null)", "private to the prelude");
    rejects("__thread_outcome_value(null)", "private to the prelude");
    rejects("run := () { maker := () -> int[] { return [1] }; consume := (int[] x) -> int { return x[0] }; data := maker(); t := Thread::spawn(move data, consume) }", "unproven construction");
    rejects("produce := () -> int[] { return [1] }\nconsume := (int[] x) -> int { return x[0] }\nrun := () { first := Thread::spawn(produce); r := first.join_result(); data := r.value(); alias := data; second := Thread::spawn(move data, consume) }", "live scoped alias");
    Frontend f;
    frontend_init(&f); f.natives = native_catalog();
    assert(frontend_run(&f, "outcome-runtime.oby", strdup(
        "fresh_output := () -> int[] { return [42] }\n"
        "failed_output := () -> int { values := [1]; return values[3] }\n"
        "void_output := () {}\n"
        "null_output := () -> String { return null }\n"
        "consume_output := (move int[] data) -> int { return data[0] }\n"
        "recover_pipeline := () -> int { first := Thread::spawn(fresh_output); r := first.join_result(); data := r.value(); next := Thread::spawn(move data, consume_output); return next.join() }\n"
        "plain_pipeline := () -> int { first := Thread::spawn(fresh_output); data := first.join(); next := Thread::spawn(move data, consume_output); return next.join() }\n"
        "recover_owned := () -> int { t := Thread::spawn(fresh_output); r := t.join_result(); if not r.ok() { return -1 }; values := r.value(); return values[0] }\n"
        "recover_failed := () -> int { t := Thread::spawn(failed_output); r := t.join_result(); if r.ok() { return -1 }; if r.error().length > 0 and r.trace().length > 0 { return 42 }; return -1 }\n"
        "recover_void := () { t := Thread::spawn(void_output); r := t.join_result(); r.value() }\n"
        "recover_untaken := () { t := Thread::spawn(fresh_output); r := t.join_result() }\n"
        "recover_twice := () -> int { t := Thread::spawn(fresh_output); r := t.join_result(); first := r.value(); second := r.value(); return second[0] }\n"
        "recover_failed_value := () -> int { t := Thread::spawn(failed_output); r := t.join_result(); return r.value() }\n"
        "recover_join_again := () { t := Thread::spawn(void_output); r := t.join_result(); t.join() }\n"
        "recover_result_again := () { t := Thread::spawn(void_output); t.join(); r := t.join_result() }\n")));
    BytecodeProgram *p = bytecode_generate(&f.sema, &f.arena);
    assert(p);
    size_t size;
    unsigned char *bytes = image_write(p->functions->buffer, p->functions->length, 0, p->global_size, &size);
    Image image, foreign;
    assert(bytes && image_load(bytes, size, &image) && image_load(bytes, size, &foreign));
    free(bytes); frontend_free(&f); bytecode_program_free(p);
    VM vm;
    vm_init(&vm, image.global_size, native_host());
    assert(!vm_run(&vm, image.entry));
    VMError error;
    int32_t number = -1;
    assert(!vm_call(&vm, (Obj *)find(&image, "recover_owned"), NULL, 0, &number, sizeof number, &error) && number == 42);
    assert(!vm_call(&vm, (Obj *)find(&image, "recover_pipeline"), NULL, 0, &number, sizeof number, &error) && number == 42);
    assert(!vm_call(&vm, (Obj *)find(&image, "plain_pipeline"), NULL, 0, &number, sizeof number, &error) && number == 42);
    assert(!vm_call(&vm, (Obj *)find(&image, "recover_failed"), NULL, 0, &number, sizeof number, &error) && number == 42);
    assert(!vm_call(&vm, (Obj *)find(&image, "recover_void"), NULL, 0, NULL, 0, &error));
    assert(!vm_call(&vm, (Obj *)find(&image, "recover_untaken"), NULL, 0, NULL, 0, &error));
    assert(vm_call(&vm, (Obj *)find(&image, "recover_twice"), NULL, 0, &number, sizeof number, &error));
    assert(strstr(error.message, "already taken"));
    assert(vm_call(&vm, (Obj *)find(&image, "recover_failed_value"), NULL, 0, &number, sizeof number, &error));
    assert(strstr(error.trace, "worker:") && strstr(error.trace, "failed_output"));
    assert(vm_call(&vm, (Obj *)find(&image, "recover_join_again"), NULL, 0, NULL, 0, &error));
    assert(strstr(error.message, "joined once"));
    assert(vm_call(&vm, (Obj *)find(&image, "recover_result_again"), NULL, 0, NULL, 0, &error));
    assert(strstr(error.message, "joined once"));

    Function *fresh = find(&image, "fresh_output");
    Obj *thread = start(&image, "fresh_output");
    fail_calloc = true;
    assert(!vm_thread_join_result(thread, image.storage, fresh->result_bytes, fresh->result_drop, &error));
    assert(strstr(error.message, "out of memory"));
    fail_mutex = true;
    assert(!vm_thread_join_result(thread, image.storage, fresh->result_bytes, fresh->result_drop, &error));
    assert(strstr(error.message, "cannot initialize"));
    fail_join = true;
    assert(!vm_thread_join_result(thread, image.storage, fresh->result_bytes, fresh->result_drop, &error));
    assert(strstr(error.message, "OS thread join failed"));
    Obj *result = vm_thread_join_result(thread, image.storage, fresh->result_bytes, fresh->result_drop, &error);
    assert(result);
    release(thread); /* Result owner is independent of the joined handle. */
    Array *values = NULL;
    assert(vm_thread_outcome_value(result, foreign.storage, &values, sizeof values, fresh->result_drop, &error));
    assert(!values && strstr(error.message, "type/artifact"));
    assert(!vm_thread_outcome_value(result, image.storage, &values, sizeof values, fresh->result_drop, &error));
    release(result);
    assert(values->length == 1 && *(int32_t *)values->buffer == 42);
    ob_destroy(vm.schema, fresh->result_drop, (Obj *)values);

    result = outcome(&image, "failed_output", &thread);
    release(thread);
    number = 123;
    assert(!vm_thread_outcome_ok(result, &number, &error) && number == 0);
    fail_malloc = true;
    assert(!vm_thread_outcome_text(result, false, &error));
    assert(strstr(error.message, "out of memory"));
    String *a = vm_thread_outcome_text(result, false, &error), *b = vm_thread_outcome_text(result, false, &error);
    String *trace = vm_thread_outcome_text(result, true, &error);
    assert(a && b && trace && a != b && a->length && !strcmp(string_data(a), string_data(b)));
    assert(strstr(string_data(trace), "failed_output"));
    number = 123;
    assert(vm_thread_outcome_value(result, image.storage, &number, sizeof number, DROP_NONE, &error));
    assert(number == 123 && strstr(error.trace, "failed_output"));
    release(result);
    assert(a->length && strstr(string_data(trace), "failed_output"));
    string_free(a); string_free(b); string_free(trace);

    result = outcome(&image, "null_output", &thread);
    release(thread);
    assert(!vm_thread_outcome_ok(result, &number, &error) && number == 1);
    String *null_value = (String *)(uintptr_t)1;
    assert(!vm_thread_outcome_value(result, image.storage, &null_value, sizeof null_value,
        find(&image, "null_output")->result_drop, &error) && !null_value);
    release(result);
    result = outcome(&image, "void_output", &thread);
    release(thread);
    assert(!vm_thread_outcome_value(result, image.storage, NULL, 0, DROP_NONE, &error));
    assert(vm_thread_outcome_value(result, image.storage, NULL, 0, DROP_NONE, &error));
    release(result);

    result = outcome(&image, "fresh_output", &thread);
    release(thread);
    image_free(&foreign); image_free(&image); assert(vm_close(&vm));
    assert(!vm_thread_outcome_ok(result, &number, &error) && number == 1);
    release(result); /* Last artifact reference and untaken graph are released. */
    puts("recoverable thread outcomes preserve success/failure, gate one-shot extraction and retain independent values/errors");
    return 0;
}

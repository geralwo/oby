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
#include "vm/vm.h"

int __real_pthread_create(pthread_t *, const pthread_attr_t *, void *(*)(void *), void *);
void *__real_calloc(size_t count, size_t size);
static size_t refuse_calloc = SIZE_MAX, calloc_calls;
static bool count_calloc;
void *__wrap_calloc(size_t count, size_t size) {
    return count_calloc && calloc_calls++ == refuse_calloc ? NULL : __real_calloc(count, size);
}
static bool refuse_threads, synchronize;
static pthread_barrier_t barrier;
typedef struct { void *(*entry)(void *); void *argument; } Start;
static void *wave(void *argument) {
    Start start = *(Start *)argument;
    free(argument);
    pthread_barrier_wait(&barrier);
    return start.entry(start.argument);
}
int __wrap_pthread_create(pthread_t *thread, const pthread_attr_t *attr, void *(*entry)(void *), void *argument) {
    if (refuse_threads) return EAGAIN;
    if (!synchronize) return __real_pthread_create(thread, attr, entry, argument);
    Start *start = malloc(sizeof *start);
    assert(start); *start = (Start){entry, argument};
    int status = __real_pthread_create(thread, attr, wave, start);
    if (status) free(start);
    return status;
}
static void rejects(const char *source, const char *reason) {
    Frontend f;
    frontend_init(&f); f.natives = native_catalog(); diag_set_capture(&f.diag, true);
    bool ok = frontend_run(&f, "thread-invalid.oby", strdup(source));
    bool found = false;
    for (size_t i = 0; i < array_length(f.diag.entries); i++)
        if (strstr(((DiagEntry *)array_get(f.diag.entries, i))->message, reason)) found = true;
    if (ok || !found) {
        fprintf(stderr, "expected %s in %s\n", reason, source);
        for (size_t i = 0; i < array_length(f.diag.entries); i++) fprintf(stderr, "%s\n", ((DiagEntry *)array_get(f.diag.entries, i))->message);
        abort();
    }
    frontend_free(&f);
}
static Function *find(Image *image, const char *name) {
    for (size_t i = 0; i < image->count; i++)
        if (image->functions[i]->name && !strcmp(image->functions[i]->name, name)) return image->functions[i];
    abort();
}
int main(void) {
    rejects("f := (int n) -> int { return n }\nt := Thread::spawn(\"bad\", f)", "does not match");
    rejects("f := (int n) -> int { return n }\nt := Thread::spawn(f)", "inputs must match");
    rejects("f := () {}\nt := Thread::spawn<int>(f)", "infers its result");
    rejects("f := () {}\nt := Thread::spawn(f)\n__thread_join(t)", "private to the prelude");
    rejects("Thread<int> t = {}", "only be created");
    rejects("type Fake extends Thread<int> = {}", "cannot inherit");
    rejects("type Fake<T> extends Thread<T> = {}\nFake<int> fake = {}", "cannot inherit");
    rejects("f := () { print(\"worker\") }\nt := Thread::spawn(f)", "unverified concurrency effects");
    rejects("state := 1\nf := () -> int { return $state }\nt := Thread::spawn(f)", "unverified concurrency effects");
    rejects("run := () { values := [1]; alias := values; f := (int[] x) -> int { return x.length }; t := Thread::spawn(move values, f) }", "live scoped alias");
    rejects("run := () { values := [1]; f := () -> int { return values.length }; t := Thread::spawn(move f) }", "unproven construction");
    rejects("run := () { values := [1]; f := (int[] x) -> int { return x.length }; t := Thread::spawn(move values, f); print(\"${values.length}\") }", "parent uses");

    Frontend f;
    frontend_init(&f); f.natives = native_catalog();
    assert(frontend_run(&f, "thread-runtime.oby", strdup(
        "twice := (int n) -> int { return n * 2 }\n"
        "launch_wave := () -> int { a := Thread::spawn(20, twice); b := Thread::spawn(1, twice); return a.join() + b.join() }\n"
        "owned := (move int[] data) -> int[] { return move data }\n"
        "launch_owned := () -> int { byte prefix = 1; data := [42]; t := Thread::spawn(move data, owned); result := t.join(); return result[0] }\n"
        "bad_worker := (int n) -> int { data := [n]; return data[5] }\n"
        "launch_bad := () -> int { t := Thread::spawn(1, bad_worker); return t.join() }\n"
        "launch_twice := () -> int { t := Thread::spawn(1, twice); first := t.join(); return t.join() }\n"
        "launch_unjoined := () { data := [1]; t := Thread::spawn(move data, owned) }\n")));
    const char *removed[] = {"CancellationSource", "CancellationToken", "Channel", "Shared", "Atomic", "Mutex", "ConditionVariable"};
    for (size_t i = 0; i < sizeof removed / sizeof *removed; i++)
        assert(!scope_lookup_local(f.sema.global, removed[i]));
    BytecodeProgram *p = bytecode_generate(&f.sema, &f.arena);
    assert(p);
    size_t size;
    unsigned char *bytes = image_write(p->functions->buffer, p->functions->length, 0, p->global_size, &size);
    Image image;
    assert(bytes && image_load(bytes, size, &image));
    free(bytes); frontend_free(&f); bytecode_program_free(p);
    VM vm;
    vm_init(&vm, image.global_size, native_host());
    assert(!vm_run(&vm, image.entry));
    VMError error;
    int32_t result = -1;
    assert(!pthread_barrier_init(&barrier, NULL, 2));
    synchronize = true;
    assert(!vm_call(&vm, (Obj *)find(&image, "launch_wave"), NULL, 0, &result, sizeof result, &error));
    synchronize = false;
    pthread_barrier_destroy(&barrier);
    assert(result == 42);
    assert(!vm_call(&vm, (Obj *)find(&image, "launch_owned"), NULL, 0, &result, sizeof result, &error) && result == 42);
    refuse_threads = true;
    assert(vm_call(&vm, (Obj *)find(&image, "launch_owned"), NULL, 0, &result, sizeof result, &error));
    refuse_threads = false;
    assert(strstr(error.message, "cannot start OS thread"));
    refuse_threads = true;
    count_calloc = true; calloc_calls = 0;
    assert(vm_call(&vm, (Obj *)find(&image, "launch_owned"), NULL, 0, &result, sizeof result, &error));
    count_calloc = false;
    size_t staged = calloc_calls;
    assert(staged >= 4);
    for (size_t i = 0; i < staged; i++) {
        count_calloc = true; calloc_calls = 0; refuse_calloc = i;
        assert(vm_call(&vm, (Obj *)find(&image, "launch_owned"), NULL, 0, &result, sizeof result, &error));
        count_calloc = false; refuse_calloc = SIZE_MAX;
        assert(error.message[0] && vm.frame_count == 0);
    }
    refuse_threads = false;
    assert(!vm_call(&vm, (Obj *)find(&image, "launch_owned"), NULL, 0, &result, sizeof result, &error) && result == 42);
    assert(vm_call(&vm, (Obj *)find(&image, "launch_bad"), NULL, 0, &result, sizeof result, &error));
    assert(error.message[0] && strstr(error.trace, "worker:") && strstr(error.trace, "bad_worker"));
    assert(vm_call(&vm, (Obj *)find(&image, "launch_twice"), NULL, 0, &result, sizeof result, &error));
    assert(strstr(error.message, "joined once"));
    assert(!vm_call(&vm, (Obj *)find(&image, "launch_unjoined"), NULL, 0, NULL, 0, &error));
    Function *owned_entry = find(&image, "launch_owned");
    image_free(&image);
    assert(!vm_call(&vm, (Obj *)owned_entry, NULL, 0, &result, sizeof result, &error) && result == 42);
    assert(vm_close(&vm));
    puts("language threads enforce source transfers, overlap on pthreads, adopt owned results and unwind launch/join failures");
    return 0;
}

#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include "vm/thread.h"
#include "bytecode/program.h"

typedef struct {
    ObjResource object;
    _Atomic unsigned refs;
    pthread_mutex_t mutex;
    pthread_t thread;
    bool started, joined;
    VMWorkerTask *task;
    VMWorkerResult *result;
    BytecodeStorage *storage;
    size_t size;
    uint32_t drop;
    int status;
    VMError error;
} Thread;
static int reject(VMError *error, const char *message) {
    if (error) { memset(error, 0, sizeof *error); snprintf(error->message, sizeof error->message, "%s", message); }
    return 1;
}
static void release(Thread *thread) {
    if (atomic_fetch_sub_explicit(&thread->refs, 1, memory_order_acq_rel) != 1) return;
    vm_worker_result_release(thread->result);
    vm_worker_task_close(thread->task);
    bytecode_storage_release(thread->storage);
    pthread_mutex_destroy(&thread->mutex);
    free(thread);
}
static void destroy(Obj *value) {
    Thread *thread = (Thread *)value;
    pthread_mutex_lock(&thread->mutex);
    if (thread->started && !thread->joined) {
        pthread_join(thread->thread, NULL);
        thread->joined = true;
    }
    pthread_mutex_unlock(&thread->mutex);
    release(thread);
}
static void *run(void *context) {
    Thread *thread = context;
    thread->status = vm_worker_task_run(thread->task, &thread->error);
    release(thread);
    return NULL;
}
Obj *vm_thread_start(Function *program, Obj **callable, void *const *inputs, size_t count, VMError *error) {
    Thread *thread = calloc(1, sizeof *thread);
    if (!thread) { reject(error, "out of memory creating thread handle"); return NULL; }
    if (pthread_mutex_init(&thread->mutex, NULL)) {
        free(thread); reject(error, "cannot initialize thread handle"); return NULL;
    }
    thread->object = (ObjResource){{.kind = OBJ_THREAD, .size = sizeof *thread - sizeof(Obj)}, destroy};
    atomic_init(&thread->refs, 1);
    Obj *operation = callable ? *callable : NULL;
    Function *fn = operation && operation->kind == OBJ_FUNC ? (Function *)operation :
        operation && operation->kind == OBJ_CLOSURE ? ((Closure *)operation)->fn : NULL;
    thread->task = vm_worker_task_create(program, callable, inputs, count, error);
    if (!thread->task) { release(thread); return NULL; }
    thread->storage = bytecode_storage_retain(fn->storage);
    thread->size = fn->result_bytes; thread->drop = fn->result_drop;
    atomic_fetch_add_explicit(&thread->refs, 1, memory_order_relaxed);
    int status = pthread_create(&thread->thread, NULL, run, thread);
    if (status) {
        release(thread); release(thread);
        reject(error, "cannot start OS thread; committed inputs were cleaned up"); return NULL;
    }
    thread->started = true;
    return (Obj *)thread;
}
int vm_thread_join(Obj *value, BytecodeStorage *storage, void *output, size_t size, uint32_t drop, VMError *error) {
    if (!value || value->kind != OBJ_THREAD) return reject(error, "join requires a live Thread handle");
    Thread *thread = (Thread *)value;
    pthread_mutex_lock(&thread->mutex);
    if (thread->joined || !thread->started || pthread_equal(thread->thread, pthread_self())) {
        pthread_mutex_unlock(&thread->mutex); return reject(error, "thread can only be joined once from another thread");
    }
    if (thread->storage != storage || thread->size != size || thread->drop != drop) {
        pthread_mutex_unlock(&thread->mutex); return reject(error, "thread result type/artifact mismatch");
    }
    int status = pthread_join(thread->thread, NULL);
    if (status) { pthread_mutex_unlock(&thread->mutex); return reject(error, "OS thread join failed"); }
    thread->joined = true;
    if (thread->status) {
        if (error) *error = thread->error;
        pthread_mutex_unlock(&thread->mutex); return 1;
    }
    thread->result = vm_worker_task_take_result(thread->task);
    status = vm_worker_result_adopt(thread->result, storage, output, size, error);
    if (!status) { vm_worker_result_release(thread->result); thread->result = NULL; }
    pthread_mutex_unlock(&thread->mutex);
    return status;
}

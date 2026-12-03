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
typedef struct {
    ObjResource object;
    pthread_mutex_t mutex;
    bool ok, taken;
    size_t size;
    uint32_t drop;
    VMWorkerResult *result;
    BytecodeStorage *storage;
    VMError error;
} Outcome;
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
/* Success returns with the mutex held and the OS thread joined. */
static Thread *join(Obj *value, BytecodeStorage *storage, size_t size, uint32_t drop, VMError *error) {
    if (!value || value->kind != OBJ_THREAD) { reject(error, "join requires a live Thread handle"); return NULL; }
    Thread *thread = (Thread *)value;
    pthread_mutex_lock(&thread->mutex);
    if (thread->joined || !thread->started || pthread_equal(thread->thread, pthread_self())) {
        pthread_mutex_unlock(&thread->mutex); reject(error, "thread can only be joined once from another thread"); return NULL;
    }
    if (thread->storage != storage || thread->size != size || thread->drop != drop) {
        pthread_mutex_unlock(&thread->mutex); reject(error, "thread result type/artifact mismatch"); return NULL;
    }
    int status = pthread_join(thread->thread, NULL);
    if (status) { pthread_mutex_unlock(&thread->mutex); reject(error, "OS thread join failed"); return NULL; }
    thread->joined = true;
    return thread;
}
int vm_thread_join(Obj *value, BytecodeStorage *storage, void *output, size_t size, uint32_t drop, VMError *error) {
    Thread *thread = join(value, storage, size, drop, error);
    if (!thread) return 1;
    if (thread->status) {
        if (error) *error = thread->error;
        pthread_mutex_unlock(&thread->mutex); return 1;
    }
    thread->result = vm_worker_task_take_result(thread->task);
    int status = vm_worker_result_adopt(thread->result, storage, output, size, error);
    if (!status) { vm_worker_result_release(thread->result); thread->result = NULL; }
    pthread_mutex_unlock(&thread->mutex);
    return status;
}
static void destroy_outcome(Obj *value) {
    Outcome *outcome = (Outcome *)value;
    vm_worker_result_release(outcome->result);
    bytecode_storage_release(outcome->storage);
    pthread_mutex_destroy(&outcome->mutex);
    free(outcome);
}
Obj *vm_thread_join_result(Obj *value, BytecodeStorage *storage, size_t size, uint32_t drop, VMError *error) {
    /* Stage allocation before claiming the thread so a failed allocation does
       not consume the outcome. The result remains owned by the task until join. */
    Outcome *outcome = calloc(1, sizeof *outcome);
    if (!outcome) { reject(error, "out of memory creating thread outcome"); return NULL; }
    if (pthread_mutex_init(&outcome->mutex, NULL)) {
        free(outcome); reject(error, "cannot initialize thread outcome"); return NULL;
    }
    outcome->object = (ObjResource){{.kind = OBJ_THREAD_OUTCOME, .size = sizeof *outcome - sizeof(Obj)}, destroy_outcome};
    Thread *thread = join(value, storage, size, drop, error);
    if (!thread) { destroy_outcome((Obj *)outcome); return NULL; }
    outcome->storage = bytecode_storage_retain(thread->storage);
    outcome->size = thread->size; outcome->drop = thread->drop;
    outcome->ok = thread->status == 0;
    outcome->error = thread->error;
    if (outcome->ok) {
        outcome->result = vm_worker_task_take_result(thread->task);
        if (!outcome->result) {
            pthread_mutex_unlock(&thread->mutex); destroy_outcome((Obj *)outcome);
            reject(error, "successful worker has no result"); return NULL;
        }
    }
    pthread_mutex_unlock(&thread->mutex);
    return (Obj *)outcome;
}
static Outcome *get_outcome(Obj *value, VMError *error) {
    if (!value || value->kind != OBJ_THREAD_OUTCOME) { reject(error, "operation requires a live ThreadOutcome"); return NULL; }
    return (Outcome *)value;
}
int vm_thread_outcome_ok(Obj *value, int32_t *output, VMError *error) {
    Outcome *outcome = get_outcome(value, error);
    if (!outcome || !output) return reject(error, "outcome status needs a live outcome and output slot");
    *output = outcome->ok ? 1 : 0;
    return 0;
}
String *vm_thread_outcome_text(Obj *value, bool trace, VMError *error) {
    Outcome *outcome = get_outcome(value, error);
    if (!outcome) return NULL;
    String *text = string_new(outcome->ok ? "" : trace ? outcome->error.trace : outcome->error.message);
    if (!text) reject(error, "out of memory copying thread outcome error");
    return text;
}
int vm_thread_outcome_value(Obj *value, BytecodeStorage *storage, void *output, size_t size, uint32_t drop, VMError *error) {
    Outcome *outcome = get_outcome(value, error);
    if (!outcome) return 1;
    pthread_mutex_lock(&outcome->mutex);
    if (!outcome->ok) {
        if (error) *error = outcome->error;
        pthread_mutex_unlock(&outcome->mutex); return 1;
    }
    if (outcome->taken) {
        pthread_mutex_unlock(&outcome->mutex); return reject(error, "thread outcome value was already taken");
    }
    if (outcome->storage != storage || outcome->size != size || outcome->drop != drop) {
        pthread_mutex_unlock(&outcome->mutex); return reject(error, "thread outcome value type/artifact mismatch");
    }
    int status = vm_worker_result_adopt(outcome->result, storage, output, size, error);
    if (!status) {
        outcome->taken = true;
        vm_worker_result_release(outcome->result); outcome->result = NULL;
    }
    pthread_mutex_unlock(&outcome->mutex);
    return status;
}

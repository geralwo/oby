#include <pthread.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "vm/callback.h"
#include "vm/worker_internal.h"
#include "native/call.h"
#include "bytecode/program.h"

typedef struct Callback {
    ObjResource object;
    NativeCDeferred deferred;
    struct Callback *next;
    VM *vm, *foreign;
    Obj *operation;
    BytecodeStorage *storage;
    uint32_t drop;
    const DropSchema *schema;
    NativeCSignature *signature;
    NativeCClosure *closure;
    pthread_t owner, active_thread;
    pthread_mutex_t mutex;
    unsigned active;
    bool closing;
    char foreign_reason[512];
    VMError failure;
} Callback;
static void reject(VMError *error, const char *message) {
    if (error) { memset(error, 0, sizeof *error); snprintf(error->message, sizeof error->message, "%s", message); }
}
static void remember(Callback *callback, const VMError *failure) {
    if (!callback->failure.message[0]) callback->failure = *failure;
}
static void release(Callback *callback) {
    native_c_closure_free(callback->closure);
    native_c_signature_free(callback->signature);
    if (callback->foreign) { vm_close(callback->foreign); free(callback->foreign); }
    ob_destroy(callback->schema, callback->drop, callback->operation);
    bytecode_storage_release(callback->storage);
    pthread_mutex_destroy(&callback->mutex);
    free(callback);
}
static void release_deferred(NativeCDeferred *deferred) {
    release((Callback *)((unsigned char *)deferred - offsetof(Callback, deferred)));
}
static void destroy(Obj *value) {
    Callback *callback = (Callback *)value;
    pthread_mutex_lock(&callback->mutex);
    if (callback->closing) { pthread_mutex_unlock(&callback->mutex); return; }
    callback->closing = true;
    if (callback->active) {
        VMError failure; reject(&failure, "cannot destroy a callback during its invocation"); remember(callback, &failure);
        bool same_thread = pthread_equal(callback->active_thread, pthread_self());
        pthread_mutex_unlock(&callback->mutex);
        callback->deferred.release = release_deferred;
        if (!same_thread || !native_c_defer(&callback->deferred)) {
            /* An unobserved C caller must finish before the embedding host
               closes the source VM. Do not free its executable bridge here. */
            callback->next = callback->vm->deferred_callbacks;
            callback->vm->deferred_callbacks = callback;
        }
        return;
    }
    pthread_mutex_unlock(&callback->mutex);
    release(callback);
}
bool vm_callback_drain(VM *vm) {
    for (Callback *c = vm->deferred_callbacks; c; c = c->next) {
        pthread_mutex_lock(&c->mutex); bool active = c->active != 0; pthread_mutex_unlock(&c->mutex);
        if (active) return false;
    }
    Callback *callback = vm->deferred_callbacks; vm->deferred_callbacks = NULL;
    while (callback) { Callback *next = callback->next; release(callback); callback = next; }
    return true;
}
static bool enter(void *context, const void *arguments, void *result, char *error, size_t capacity) {
    Callback *callback = context;
    pthread_t current = pthread_self();
    bool foreign_thread = !pthread_equal(callback->owner, current);
    pthread_mutex_lock(&callback->mutex);
    const char *reason = callback->closing ? "callback is being destroyed" :
        callback->active && !pthread_equal(callback->active_thread, current) ? "callback is already executing on another thread" :
        foreign_thread && !callback->foreign ? callback->foreign_reason : NULL;
    if (reason) {
        VMError failure; reject(&failure, reason); remember(callback, &failure);
        snprintf(error, capacity, "%s", reason); pthread_mutex_unlock(&callback->mutex); return false;
    }
    callback->active++; callback->active_thread = current;
    VM *execution = foreign_thread ? callback->foreign : callback->vm;
    pthread_mutex_unlock(&callback->mutex);
    VMError failure;
    bool entered;
    int status = foreign_thread ? vm_call_handoff(execution, callback->operation, arguments,
        native_c_argument_bytes(callback->signature), result, native_c_result_bytes(callback->signature), &entered, &failure) :
        vm_call(execution, callback->operation, arguments, native_c_argument_bytes(callback->signature),
            result, native_c_result_bytes(callback->signature), &failure);
    pthread_mutex_lock(&callback->mutex);
    callback->active--;
    if (callback->closing && !status) { reject(&failure, "cannot destroy a callback during its invocation"); status = 1; }
    if (status) remember(callback, &failure);
    pthread_mutex_unlock(&callback->mutex);
    if (status) {
        snprintf(error, capacity, "%s", failure.message);
        if (execution->active_error && failure.trace[0]) {
            size_t used = strlen(execution->active_error->trace);
            snprintf(execution->active_error->trace + used, sizeof execution->active_error->trace - used,
                "\ncallback: %s", failure.trace);
        }
    }
    return !status;
}
Obj *vm_callback_new(VM *vm, Obj **source, const char *text, uint32_t drop, VMError *error) {
    Obj *operation = source ? *source : NULL;
    Function *function = operation && operation->kind == OBJ_CLOSURE ? ((Closure *)operation)->fn :
        operation && operation->kind == OBJ_FUNC ? (Function *)operation : NULL;
    if (!function || !vm->storage || !bytecode_storage_contains(vm->storage, function)) {
        reject(error, "callback needs a callable from the current program"); return NULL;
    }
    Callback *callback = calloc(1, sizeof *callback);
    if (!callback) { reject(error, "out of memory creating Callback"); return NULL; }
    if (pthread_mutex_init(&callback->mutex, NULL)) { free(callback); reject(error, "cannot initialize Callback mutex"); return NULL; }
    callback->vm = vm; callback->schema = vm->schema;
    char message[512];
    callback->signature = native_c_signature_read(text, message, sizeof message);
    if (!callback->signature || function->parameter_bytes != native_c_argument_bytes(callback->signature) ||
        function->result_bytes != native_c_result_bytes(callback->signature)) {
        release(callback); reject(error, "Callback signature does not match the Oby callable"); return NULL;
    }
    callback->foreign = calloc(1, sizeof *callback->foreign);
    if (!callback->foreign) { release(callback); reject(error, "out of memory preparing foreign callback context"); return NULL; }
    vm_init(callback->foreign, vm->global_size, &vm->host);
    VMError preparation;
    int status = callback->foreign->globals ? vm_prepare_callback(callback->foreign, vm->program, function, &preparation) : 1;
    if (status == 1) {
        release(callback); reject(error, "out of memory preparing foreign callback context"); return NULL;
    }
    if (status) {
        snprintf(callback->foreign_reason, sizeof callback->foreign_reason, "callback lacks a foreign-thread contract: %.450s", preparation.message);
        vm_close(callback->foreign); free(callback->foreign); callback->foreign = NULL;
    }
    callback->object = (ObjResource){{.kind = OBJ_CALLBACK, .size = sizeof *callback - sizeof(Obj)}, destroy};
    callback->owner = pthread_self(); callback->drop = drop;
    callback->closure = native_c_closure_new(callback->signature, enter, callback, message, sizeof message);
    if (!callback->closure) { release(callback); reject(error, message); return NULL; }
    callback->storage = bytecode_storage_retain(vm->storage); callback->operation = operation;
    *source = NULL;
    return (Obj *)callback;
}
void (*vm_callback_pointer(Obj *value, VMError *error))(void) {
    if (!value || value->kind != OBJ_CALLBACK) { reject(error, "pointer() requires a live Callback"); return NULL; }
    Callback *callback = (Callback *)value;
    pthread_mutex_lock(&callback->mutex); bool closing = callback->closing; pthread_mutex_unlock(&callback->mutex);
    if (closing) { reject(error, "Callback is being destroyed"); return NULL; }
    return native_c_closure_pointer(callback->closure);
}
String *vm_callback_text(Obj *value, bool trace, VMError *error) {
    if (!value || value->kind != OBJ_CALLBACK) { reject(error, "error()/trace() requires a live Callback"); return NULL; }
    Callback *callback = (Callback *)value;
    char text[2048];
    pthread_mutex_lock(&callback->mutex);
    snprintf(text, sizeof text, "%s", trace ? callback->failure.trace : callback->failure.message);
    pthread_mutex_unlock(&callback->mutex);
    String *result = string_new(text);
    if (!result) reject(error, "out of memory copying callback error");
    return result;
}

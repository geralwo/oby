#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include "vm/channel.h"
#include "vm/cancellation.h"
#include "vm/worker_internal.h"
#include "bytecode/program.h"

typedef struct ChannelWaiter {
    WaitEvent event;
    CancellationRegistration cancellation;
    struct ChannelWaiter *previous, *next;
    bool initialized, linked;
} ChannelWaiter;
typedef struct {
    _Atomic size_t refs;
    pthread_mutex_t mutex;
    BytecodeStorage *storage;
    Function *context;
    size_t capacity, size, head, tail, count;
    uint32_t transfer, drop;
    unsigned char *data;
    bool closed;
    ChannelWaiter *waiters;
} ChannelControl;
typedef struct { ObjResource object; ChannelControl *control; } ChannelHandle;
typedef struct {
    ObjResource object;
    pthread_mutex_t mutex;
    BytecodeStorage *storage;
    const DropSchema *schema;
    size_t size;
    uint32_t transfer, drop;
    VMChannelStatus status;
    bool has_data, taken;
    unsigned char data[];
} ChannelResult;

static int reject(VMError *error, const char *reason) {
    if (error) { memset(error, 0, sizeof *error); snprintf(error->message, sizeof error->message, "%s", reason); }
    return 1;
}
static void destroy_payload(const DropSchema *schema, uint32_t transfer, uint32_t drop, void *data) {
    if (!transfer) return;
    Obj *value;
    memcpy(&value, data, sizeof value);
    memset(data, 0, sizeof value);
    ob_destroy(schema, drop, value);
}
static void release(ChannelControl *control) {
    if (atomic_fetch_sub_explicit(&control->refs, 1, memory_order_acq_rel) != 1) return;
    for (size_t i = 0, index = control->head; i < control->count; i++) {
        destroy_payload(control->context->schema, control->transfer, control->drop, control->data + index * control->size);
        index = index + 1 == control->capacity ? 0 : index + 1;
    }
    free(control->data);
    pthread_mutex_destroy(&control->mutex);
    bytecode_storage_release(control->storage);
    free(control);
}
static bool retain(ChannelControl *control) {
    size_t refs = atomic_load_explicit(&control->refs, memory_order_relaxed);
    do { if (refs == SIZE_MAX) return false; }
    while (!atomic_compare_exchange_weak_explicit(&control->refs, &refs, refs + 1, memory_order_relaxed, memory_order_relaxed));
    return true;
}
static void destroy(Obj *value) {
    release(((ChannelHandle *)value)->control);
    free(value);
}
static ChannelHandle *new_handle(void) {
    ChannelHandle *handle = calloc(1, sizeof *handle);
    if (handle) handle->object = (ObjResource){{.kind = OBJ_CHANNEL, .size = sizeof *handle - sizeof(Obj)}, destroy};
    return handle;
}
bool vm_channel_valid(Obj *value, BytecodeStorage *storage) {
    if (!value || value->kind != OBJ_CHANNEL || value->flags || value->size != sizeof(ChannelHandle) - sizeof(Obj)) return false;
    ChannelHandle *handle = (ChannelHandle *)value;
    return handle->object.destroy == destroy && handle->control && handle->control->storage == storage;
}
Obj *vm_channel_create(Function *context, int64_t capacity, size_t size, uint32_t transfer, uint32_t drop, VMError *error) {
    if (error) memset(error, 0, sizeof *error);
    if (!context || !context->storage || capacity <= 0 || !size ||
        (uint64_t)capacity > SIZE_MAX / size || size > UINT32_MAX - sizeof(ChannelResult) ||
        (transfer != CONCURRENCY_TRANSFER_INLINE && transfer != CONCURRENCY_TRANSFER_OWNED) ||
        (transfer ? size != sizeof(Obj *) || !context->schema || drop >= context->schema->count : drop != DROP_NONE)) {
        reject(error, "Channel requires positive capacity and a concrete inline/owned element layout"); return NULL;
    }
    ChannelHandle *handle = new_handle();
    ChannelControl *control = calloc(1, sizeof *control);
    unsigned char *data = calloc((size_t)capacity, size);
    if (!handle || !control || !data) {
        free(handle); free(control); free(data); reject(error, "out of memory creating Channel"); return NULL;
    }
    if (pthread_mutex_init(&control->mutex, NULL)) {
        free(handle); free(control); free(data); reject(error, "cannot initialize Channel mutex"); return NULL;
    }
    atomic_init(&control->refs, 1);
    control->storage = bytecode_storage_retain(context->storage);
    control->context = context; control->capacity = (size_t)capacity; control->size = size;
    control->transfer = transfer; control->drop = drop; control->data = data;
    handle->control = control;
    return (Obj *)handle;
}
Obj *vm_channel_clone(Obj *value, BytecodeStorage *storage, VMError *error) {
    if (error) memset(error, 0, sizeof *error);
    if (!vm_channel_valid(value, storage)) { reject(error, "clone requires a matching live Channel"); return NULL; }
    ChannelHandle *copy = new_handle();
    if (!copy) { reject(error, "out of memory cloning Channel"); return NULL; }
    copy->control = ((ChannelHandle *)value)->control;
    if (!retain(copy->control)) { free(copy); reject(error, "too many Channel handles"); return NULL; }
    return (Obj *)copy;
}
static int notify(ChannelControl *control) {
    int status = 0;
    for (ChannelWaiter *waiter = control->waiters; waiter; waiter = waiter->next)
        if (wait_event_signal(&waiter->event)) status = 1;
    return status;
}
int vm_channel_close(Obj *value, BytecodeStorage *storage, VMError *error) {
    if (error) memset(error, 0, sizeof *error);
    if (!vm_channel_valid(value, storage)) return reject(error, "close requires a matching live Channel");
    ChannelControl *control = ((ChannelHandle *)value)->control;
    if (pthread_mutex_lock(&control->mutex)) return reject(error, "cannot acquire Channel mutex");
    control->closed = true;
    int status = notify(control);
    int unlock = pthread_mutex_unlock(&control->mutex);
    return status || unlock ? reject(error, "cannot notify closed Channel") : 0;
}
int vm_channel_layout(Obj *value, BytecodeStorage *storage, size_t *size, uint32_t *drop, VMError *error) {
    if (!vm_channel_valid(value, storage)) return reject(error, "operation requires a matching live Channel");
    ChannelControl *control = ((ChannelHandle *)value)->control;
    if (size) *size = control->size;
    if (drop) *drop = control->drop;
    return 0;
}
static void destroy_result(Obj *value) {
    ChannelResult *result = (ChannelResult *)value;
    if (result->has_data && !result->taken) destroy_payload(result->schema, result->transfer, result->drop, result->data);
    pthread_mutex_destroy(&result->mutex);
    bytecode_storage_release(result->storage);
    free(result);
}
static ChannelResult *new_result(ChannelControl *control, bool send, VMError *error) {
    size_t bytes = sizeof(ChannelResult) + control->size;
    ChannelResult *result = calloc(1, bytes);
    if (!result) { reject(error, "out of memory creating Channel result"); return NULL; }
    if (pthread_mutex_init(&result->mutex, NULL)) { free(result); reject(error, "cannot initialize Channel result"); return NULL; }
    result->object = (ObjResource){{.kind = send ? OBJ_CHANNEL_SEND_RESULT : OBJ_CHANNEL_RECEIVE_RESULT,
        .size = (uint32_t)(bytes - sizeof(Obj))}, destroy_result};
    result->storage = bytecode_storage_retain(control->storage);
    result->schema = control->context->schema;
    result->size = control->size; result->transfer = control->transfer; result->drop = control->drop;
    return result;
}
static int park(ChannelControl *control, ChannelWaiter *waiter, Obj *token, VMError *error) {
    /* Enter and leave with the queue mutex held. Cancellation only acquires
       its own state mutex and event mutex, never this application mutex. */
    if (!waiter->initialized) {
        if (wait_event_init(&waiter->event)) return reject(error, "cannot initialize Channel wait");
        waiter->initialized = true;
        if (token && vm_cancellation_register(token, control->storage, &waiter->cancellation, &waiter->event, error)) return 1;
        waiter->next = control->waiters;
        if (waiter->next) waiter->next->previous = waiter;
        control->waiters = waiter; waiter->linked = true;
    }
    pthread_mutex_unlock(&control->mutex);
    int status = wait_event_wait(&waiter->event);
    int lock = pthread_mutex_lock(&control->mutex);
    if (lock) abort(); /* A valid ordinary mutex must be reacquired before cleanup. */
    return status ? reject(error, "Channel wait failed") : 0;
}
static void detach(ChannelControl *control, ChannelWaiter *waiter) {
    if (waiter->linked) {
        if (waiter->previous) waiter->previous->next = waiter->next;
        else control->waiters = waiter->next;
        if (waiter->next) waiter->next->previous = waiter->previous;
    }
    vm_cancellation_unregister(&waiter->cancellation);
    if (waiter->initialized) wait_event_destroy(&waiter->event);
}
static Obj *operate(Obj *value, BytecodeStorage *storage, void *source, Obj *token, bool send, bool try_only, VMError *error) {
    if (error) memset(error, 0, sizeof *error);
    if (!vm_channel_valid(value, storage)) { reject(error, "operation requires a matching live Channel"); return NULL; }
    if (token && !vm_cancellation_valid(token, storage)) { reject(error, "Channel cancellation requires a matching live token"); return NULL; }
    ChannelControl *control = ((ChannelHandle *)value)->control;
    if (send && vm_validate_owned_value(control->context, source, control->size, control->transfer, control->drop, error)) return NULL;
    ChannelResult *result = new_result(control, send, error);
    if (!result) return NULL;
    if (!retain(control)) { destroy_result((Obj *)result); reject(error, "too many active Channel operations"); return NULL; }
    if (pthread_mutex_lock(&control->mutex)) {
        destroy_result((Obj *)result); release(control); reject(error, "cannot acquire Channel mutex"); return NULL;
    }
    ChannelWaiter waiter = {0};
    bool failed = false, changed = false;
    for (;;) {
        bool cancelled = false;
        if (waiter.cancellation.control) cancelled = vm_cancellation_registered_query(&waiter.cancellation);
        else if (token && vm_cancellation_query(token, storage, &cancelled, error)) { failed = true; break; }
        if (cancelled) { result->status = VM_CHANNEL_CANCELLED; break; }
        if (send ? control->closed : control->closed && !control->count) { result->status = VM_CHANNEL_CLOSED; break; }
        if (send ? control->count < control->capacity : control->count != 0) {
            if (send) {
                memcpy(control->data + control->tail * control->size, source, control->size);
                control->tail = control->tail + 1 == control->capacity ? 0 : control->tail + 1;
                control->count++;
            } else {
                void *slot = control->data + control->head * control->size;
                memcpy(result->data, slot, control->size);
                memset(slot, 0, control->size);
                result->has_data = true;
                control->head = control->head + 1 == control->capacity ? 0 : control->head + 1;
                control->count--;
            }
            result->status = VM_CHANNEL_OK;
            changed = true;
            break;
        }
        if (try_only) { result->status = send ? VM_CHANNEL_FULL : VM_CHANNEL_EMPTY; break; }
        if (park(control, &waiter, token, error)) { failed = true; break; }
    }
    if (!failed && send) {
        if (result->status != VM_CHANNEL_OK) { memcpy(result->data, source, control->size); result->has_data = true; }
        if (control->transfer) memset(source, 0, control->size);
    }
    detach(control, &waiter);
    if (changed) (void)notify(control); /* Commit cannot be rolled back after ownership moves. */
    pthread_mutex_unlock(&control->mutex);
    release(control);
    if (failed) { destroy_result((Obj *)result); return NULL; }
    return (Obj *)result;
}
Obj *vm_channel_send(Obj *value, BytecodeStorage *storage, void *source, Obj *token, bool try_only, VMError *error) {
    return operate(value, storage, source, token, true, try_only, error);
}
Obj *vm_channel_receive(Obj *value, BytecodeStorage *storage, Obj *token, bool try_only, VMError *error) {
    return operate(value, storage, NULL, token, false, try_only, error);
}
static ChannelResult *checked_result(Obj *value, BytecodeStorage *storage, VMError *error) {
    if (!value || (value->kind != OBJ_CHANNEL_SEND_RESULT && value->kind != OBJ_CHANNEL_RECEIVE_RESULT) ||
        value->flags || value->size < sizeof(ChannelResult) - sizeof(Obj) ||
        ((ChannelResult *)value)->object.destroy != destroy_result || ((ChannelResult *)value)->storage != storage) {
        reject(error, "operation requires a matching live Channel result"); return NULL;
    }
    return (ChannelResult *)value;
}
int vm_channel_result_status(Obj *value, BytecodeStorage *storage, VMChannelStatus *status, VMError *error) {
    if (error) memset(error, 0, sizeof *error);
    ChannelResult *result = checked_result(value, storage, error);
    if (!result || !status) return result ? reject(error, "Channel status requires output storage") : 1;
    *status = result->status;
    return 0;
}
int vm_channel_result_take(Obj *value, BytecodeStorage *storage, bool unsent, void *output,
                            size_t size, uint32_t drop, VMError *error) {
    if (error) memset(error, 0, sizeof *error);
    ChannelResult *result = checked_result(value, storage, error);
    if (!result) return 1;
    if (!output || size != result->size || drop != result->drop ||
        (unsent ? value->kind != OBJ_CHANNEL_SEND_RESULT || result->status == VM_CHANNEL_OK :
            value->kind != OBJ_CHANNEL_RECEIVE_RESULT || result->status != VM_CHANNEL_OK))
        return reject(error, "Channel result extraction requires the matching successful receive or unsent payload");
    if (pthread_mutex_lock(&result->mutex)) return reject(error, "cannot acquire Channel result");
    if (result->taken || !result->has_data) {
        pthread_mutex_unlock(&result->mutex); return reject(error, "Channel result value can only be taken once");
    }
    memcpy(output, result->data, size);
    if (result->transfer) memset(result->data, 0, size);
    result->taken = true;
    pthread_mutex_unlock(&result->mutex);
    return 0;
}

#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include "vm/cancellation.h"
#include "bytecode/program.h"

typedef struct {
    _Atomic size_t refs;
    _Atomic bool cancelled;
    BytecodeStorage *storage;
} CancellationControl;
typedef struct { ObjResource object; CancellationControl *control; } CancellationHandle;

static int reject(VMError *error, const char *reason) {
    if (error) { memset(error, 0, sizeof *error); snprintf(error->message, sizeof error->message, "%s", reason); }
    return 1;
}
static void release(CancellationControl *control) {
    if (atomic_fetch_sub_explicit(&control->refs, 1, memory_order_acq_rel) != 1) return;
    bytecode_storage_release(control->storage);
    free(control);
}
static void destroy(Obj *value) {
    release(((CancellationHandle *)value)->control);
    free(value);
}
static CancellationHandle *new_handle(ObjKind kind) {
    CancellationHandle *handle = calloc(1, sizeof *handle);
    if (handle) handle->object = (ObjResource){{.kind = kind, .size = sizeof *handle - sizeof(Obj)}, destroy};
    return handle;
}
bool vm_cancellation_valid(Obj *value, BytecodeStorage *storage) {
    if (!value || (value->kind != OBJ_CANCELLATION_SOURCE && value->kind != OBJ_CANCELLATION_TOKEN) ||
        value->flags || value->size != sizeof(CancellationHandle) - sizeof(Obj)) return false;
    CancellationHandle *handle = (CancellationHandle *)value;
    return handle->object.destroy == destroy && handle->control && handle->control->storage == storage;
}
Obj *vm_cancellation_source(Function *context, VMError *error) {
    if (error) memset(error, 0, sizeof *error);
    if (!context || !context->storage) { reject(error, "cancellation source requires a retained artifact"); return NULL; }
    CancellationHandle *handle = new_handle(OBJ_CANCELLATION_SOURCE);
    CancellationControl *control = calloc(1, sizeof *control);
    if (!handle || !control) {
        free(handle); free(control); reject(error, "out of memory creating cancellation source"); return NULL;
    }
    atomic_init(&control->refs, 1);
    atomic_init(&control->cancelled, false);
    control->storage = bytecode_storage_retain(context->storage);
    handle->control = control;
    return (Obj *)handle;
}
static Obj *clone(Obj *value, BytecodeStorage *storage, ObjKind kind, VMError *error) {
    if (error) memset(error, 0, sizeof *error);
    if (!vm_cancellation_valid(value, storage)) { reject(error, "operation requires a matching live cancellation handle"); return NULL; }
    CancellationHandle *copy = new_handle(kind);
    if (!copy) { reject(error, "out of memory cloning cancellation handle"); return NULL; }
    CancellationControl *control = ((CancellationHandle *)value)->control;
    size_t refs = atomic_load_explicit(&control->refs, memory_order_relaxed);
    do {
        if (refs == SIZE_MAX) { free(copy); reject(error, "too many cancellation handles"); return NULL; }
    } while (!atomic_compare_exchange_weak_explicit(&control->refs, &refs, refs + 1, memory_order_relaxed, memory_order_relaxed));
    copy->control = control;
    return (Obj *)copy;
}
Obj *vm_cancellation_clone(Obj *value, BytecodeStorage *storage, VMError *error) {
    if (!vm_cancellation_valid(value, storage)) {
        reject(error, "clone requires a matching live cancellation handle"); return NULL;
    }
    return clone(value, storage, (ObjKind)value->kind, error);
}
Obj *vm_cancellation_token(Obj *source, BytecodeStorage *storage, VMError *error) {
    if (!vm_cancellation_valid(source, storage) || source->kind != OBJ_CANCELLATION_SOURCE) {
        reject(error, "token requires a matching live CancellationSource"); return NULL;
    }
    return clone(source, storage, OBJ_CANCELLATION_TOKEN, error);
}
int vm_cancellation_request(Obj *source, BytecodeStorage *storage, VMError *error) {
    if (error) memset(error, 0, sizeof *error);
    if (!vm_cancellation_valid(source, storage) || source->kind != OBJ_CANCELLATION_SOURCE)
        return reject(error, "cancel requires a matching live CancellationSource");
    atomic_store_explicit(&((CancellationHandle *)source)->control->cancelled, true, memory_order_seq_cst);
    return 0;
}
int vm_cancellation_query(Obj *value, BytecodeStorage *storage, bool *cancelled, VMError *error) {
    if (error) memset(error, 0, sizeof *error);
    if (!vm_cancellation_valid(value, storage) || !cancelled)
        return reject(error, "query requires a matching live cancellation handle and result");
    *cancelled = atomic_load_explicit(&((CancellationHandle *)value)->control->cancelled, memory_order_seq_cst);
    return 0;
}

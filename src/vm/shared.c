#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include "vm/shared.h"
#include "vm/worker_internal.h"
#include "bytecode/program.h"

typedef struct {
    _Atomic size_t refs;
    pthread_mutex_t mutex;
    BytecodeStorage *storage;
    const DropSchema *schema;
    void *data;
    size_t size;
    uint32_t transfer, drop;
} SharedControl;
typedef struct { ObjResource object; SharedControl *control; } SharedHandle;
static _Thread_local SharedControl *locked;

static int reject(VMError *error, const char *reason) {
    if (error) { memset(error, 0, sizeof *error); snprintf(error->message, sizeof error->message, "%s", reason); }
    return 1;
}
static void release(SharedControl *control) {
    if (atomic_fetch_sub_explicit(&control->refs, 1, memory_order_acq_rel) != 1) return;
    if (control->transfer) {
        Obj *value;
        memcpy(&value, control->data, sizeof value);
        ob_destroy(control->schema, control->drop, value);
    }
    free(control->data);
    bytecode_storage_release(control->storage);
    pthread_mutex_destroy(&control->mutex);
    free(control);
}
static void destroy(Obj *value) {
    SharedHandle *handle = (SharedHandle *)value;
    release(handle->control);
    free(handle);
}
bool vm_shared_valid(Obj *value, BytecodeStorage *storage) {
    if (!value || value->kind != OBJ_SHARED || value->flags ||
        value->size != sizeof(SharedHandle) - sizeof(Obj)) return false;
    SharedHandle *handle = (SharedHandle *)value;
    return handle->object.destroy == destroy && handle->control && handle->control->storage == storage;
}
static SharedHandle *new_handle(void) {
    SharedHandle *handle = calloc(1, sizeof *handle);
    if (handle) handle->object = (ObjResource){{.kind = OBJ_SHARED, .size = sizeof *handle - sizeof(Obj)}, destroy};
    return handle;
}
Obj *vm_shared_create(Function *type_owner, void *source, size_t size, uint32_t transfer, uint32_t drop, VMError *error) {
    if (error) memset(error, 0, sizeof *error);
    if (vm_validate_owned_value(type_owner, source, size, transfer, drop, error)) return NULL;
    SharedHandle *handle = new_handle();
    SharedControl *control = calloc(1, sizeof *control);
    void *data = calloc(size, 1);
    if (!handle || !control || !data) {
        free(handle); free(control); free(data);
        reject(error, "out of memory creating Shared"); return NULL;
    }
    if (pthread_mutex_init(&control->mutex, NULL)) {
        free(handle); free(control); free(data);
        reject(error, "cannot initialize Shared mutex"); return NULL;
    }
    atomic_init(&control->refs, 1);
    control->storage = bytecode_storage_retain(type_owner->storage);
    control->schema = type_owner->schema;
    control->data = data; control->size = size; control->transfer = transfer; control->drop = drop;
    memcpy(data, source, size);
    if (transfer) memset(source, 0, size);
    handle->control = control;
    return (Obj *)handle;
}
Obj *vm_shared_clone(Obj *value, BytecodeStorage *storage, VMError *error) {
    if (error) memset(error, 0, sizeof *error);
    if (!vm_shared_valid(value, storage)) { reject(error, "clone requires a matching live Shared handle"); return NULL; }
    SharedHandle *copy = new_handle();
    if (!copy) { reject(error, "out of memory cloning Shared handle"); return NULL; }
    SharedControl *control = ((SharedHandle *)value)->control;
    size_t refs = atomic_load_explicit(&control->refs, memory_order_relaxed);
    do {
        if (refs == SIZE_MAX) { free(copy); reject(error, "too many Shared handles"); return NULL; }
    } while (!atomic_compare_exchange_weak_explicit(&control->refs, &refs, refs + 1, memory_order_relaxed, memory_order_relaxed));
    copy->control = control;
    return (Obj *)copy;
}
int vm_shared_with_lock(VM *vm, Obj *value, Obj *operation, void *result, size_t capacity, VMError *error) {
    return vm_shared_with_locks(vm, &value, 1, operation, result, capacity, error);
}
static int control_order(const void *left, const void *right) {
    uintptr_t a = (uintptr_t)*(SharedControl *const *)left, b = (uintptr_t)*(SharedControl *const *)right;
    return (a > b) - (a < b);
}
int vm_shared_with_locks(VM *vm, Obj *const *values, size_t count, Obj *operation,
                         void *result, size_t capacity, VMError *error) {
    if (error) memset(error, 0, sizeof *error);
    if (!values || !count || count > SIZE_MAX / sizeof(VMScopedBorrow) || count > SIZE_MAX / sizeof(SharedControl *))
        return reject(error, "with_locks requires concrete Shared handles");
    if (locked) return reject(error, "recursive or nested Shared lock acquisition requires one with_locks operation");
    SharedControl *single;
    VMScopedBorrow single_borrow;
    SharedControl **controls = count == 1 ? &single : malloc(count * sizeof *controls);
    VMScopedBorrow *borrows = count == 1 ? &single_borrow : malloc(count * sizeof *borrows);
    int status = 1;
    size_t unique = 0, retained = 0, acquired = 0;
    if (!controls || !borrows) { reject(error, "out of memory staging Shared locks"); goto done; }
    for (size_t i = 0; i < count; i++) {
        if (!vm_shared_valid(values[i], vm->storage)) {
            reject(error, "with_lock requires a matching live Shared handle"); goto done;
        }
        SharedControl *control = ((SharedHandle *)values[i])->control;
        controls[i] = control;
        borrows[i] = (VMScopedBorrow){control->data, control->size, control->transfer, control->drop};
    }
    if (count > 1) qsort(controls, count, sizeof *controls, control_order);
    for (size_t i = 0; i < count; i++)
        if (!unique || controls[i] != controls[unique - 1]) controls[unique++] = controls[i];
    /* Retain distinct controls before locking; duplicate arguments keep their
       original borrow positions but acquire their common mutex only once. */
    for (; retained < unique; retained++) {
        SharedControl *control = controls[retained];
        size_t refs = atomic_load_explicit(&control->refs, memory_order_relaxed);
        do {
            if (refs == SIZE_MAX) { reject(error, "too many active Shared operations"); goto done; }
        } while (!atomic_compare_exchange_weak_explicit(&control->refs, &refs, refs + 1, memory_order_relaxed, memory_order_relaxed));
    }
    for (; acquired < unique; acquired++)
        if (pthread_mutex_lock(&controls[acquired]->mutex)) { reject(error, "cannot acquire Shared mutex"); goto done; }
    locked = controls[0];
    status = vm_call_scoped_many(vm, operation, borrows, count, result, capacity, error);
    locked = NULL;
done:
    while (acquired) {
        int unlock_status = pthread_mutex_unlock(&controls[--acquired]->mutex);
        if (!status && unlock_status) status = reject(error, "cannot release Shared mutex");
    }
    while (retained) release(controls[--retained]);
    if (count != 1) { free(controls); free(borrows); }
    return status;
}

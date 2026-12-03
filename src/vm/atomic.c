#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include "vm/atomic.h"
#include "bytecode/program.h"

typedef struct {
    _Atomic size_t refs;
    _Atomic uint64_t bits;
    size_t width;
    BytecodeStorage *storage;
} AtomicControl;
typedef struct { ObjResource object; AtomicControl *control; } AtomicHandle;

static int reject(VMError *error, const char *reason) {
    if (error) { memset(error, 0, sizeof *error); snprintf(error->message, sizeof error->message, "%s", reason); }
    return 1;
}
static void release(AtomicControl *control) {
    if (atomic_fetch_sub_explicit(&control->refs, 1, memory_order_acq_rel) != 1) return;
    bytecode_storage_release(control->storage);
    free(control);
}
static void destroy(Obj *value) {
    release(((AtomicHandle *)value)->control);
    free(value);
}
static bool supported(size_t width) { return width == 1 || width == 2 || width == 4 || width == 8; }
static uint64_t mask(size_t width) { return width == 8 ? UINT64_MAX : (UINT64_C(1) << (width * 8)) - 1; }
static AtomicHandle *new_handle(void) {
    AtomicHandle *handle = calloc(1, sizeof *handle);
    if (handle) handle->object = (ObjResource){{.kind = OBJ_ATOMIC, .size = sizeof *handle - sizeof(Obj)}, destroy};
    return handle;
}
bool vm_atomic_valid(Obj *value, BytecodeStorage *storage) {
    if (!value || value->kind != OBJ_ATOMIC || value->flags || value->size != sizeof(AtomicHandle) - sizeof(Obj)) return false;
    AtomicHandle *handle = (AtomicHandle *)value;
    return handle->object.destroy == destroy && handle->control && handle->control->storage == storage && supported(handle->control->width);
}
Obj *vm_atomic_create(Function *context, size_t width, uint64_t initial, VMError *error) {
    if (error) memset(error, 0, sizeof *error);
    if (!context || !context->storage || !supported(width)) {
        reject(error, "Atomic requires a retained artifact and an integer width"); return NULL;
    }
    AtomicHandle *handle = new_handle();
    AtomicControl *control = calloc(1, sizeof *control);
    if (!handle || !control) {
        free(handle); free(control); reject(error, "out of memory creating Atomic"); return NULL;
    }
    atomic_init(&control->refs, 1);
    atomic_init(&control->bits, initial & mask(width));
    control->width = width;
    control->storage = bytecode_storage_retain(context->storage);
    handle->control = control;
    return (Obj *)handle;
}
Obj *vm_atomic_clone(Obj *value, BytecodeStorage *storage, VMError *error) {
    if (error) memset(error, 0, sizeof *error);
    if (!vm_atomic_valid(value, storage)) { reject(error, "clone requires a matching live Atomic handle"); return NULL; }
    AtomicHandle *copy = new_handle();
    if (!copy) { reject(error, "out of memory cloning Atomic"); return NULL; }
    AtomicControl *control = ((AtomicHandle *)value)->control;
    size_t refs = atomic_load_explicit(&control->refs, memory_order_relaxed);
    do {
        if (refs == SIZE_MAX) { free(copy); reject(error, "too many Atomic handles"); return NULL; }
    } while (!atomic_compare_exchange_weak_explicit(&control->refs, &refs, refs + 1, memory_order_relaxed, memory_order_relaxed));
    copy->control = control;
    return (Obj *)copy;
}
int vm_atomic_apply(Obj *value, BytecodeStorage *storage, size_t width, VMAtomicOperation operation,
                     uint64_t operand, uint64_t expected, uint64_t *observed, bool *exchanged, VMError *error) {
    if (error) memset(error, 0, sizeof *error);
    if (!vm_atomic_valid(value, storage)) return reject(error, "operation requires a matching live Atomic handle");
    AtomicControl *control = ((AtomicHandle *)value)->control;
    if (width != control->width || operation > VM_ATOMIC_FETCH_SUB || (int)operation < 0)
        return reject(error, "Atomic operation/type layout mismatch");
    uint64_t bit_mask = mask(width), previous = 0;
    bool changed = false;
    operand &= bit_mask; expected &= bit_mask;
    switch (operation) {
    case VM_ATOMIC_LOAD: previous = atomic_load_explicit(&control->bits, memory_order_seq_cst); break;
    case VM_ATOMIC_STORE: atomic_store_explicit(&control->bits, operand, memory_order_seq_cst); break;
    case VM_ATOMIC_EXCHANGE: previous = atomic_exchange_explicit(&control->bits, operand, memory_order_seq_cst); break;
    case VM_ATOMIC_COMPARE_EXCHANGE:
        previous = expected;
        changed = atomic_compare_exchange_strong_explicit(&control->bits, &previous, operand, memory_order_seq_cst, memory_order_seq_cst);
        break;
    case VM_ATOMIC_FETCH_ADD: case VM_ATOMIC_FETCH_SUB: {
        previous = atomic_load_explicit(&control->bits, memory_order_seq_cst);
        uint64_t next;
        do {
            next = (operation == VM_ATOMIC_FETCH_ADD ? previous + operand : previous - operand) & bit_mask;
        } while (!atomic_compare_exchange_weak_explicit(&control->bits, &previous, next, memory_order_seq_cst, memory_order_seq_cst));
        break;
    }
    }
    if (observed) *observed = previous;
    if (exchanged) *exchanged = changed;
    return 0;
}

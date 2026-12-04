#ifndef OBY_VM_H
#define OBY_VM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdatomic.h>
#include "core/arena.h"
#include "core/context.h"
#include "core/closure.h"
#include "bytecode/function.h"

#define VM_FRAMES_MAX 256
#define VM_STACK_INIT 4096   /* bytes */
/* The execution state of one executing function. Registers live at byte
   offsets from `base` into the VM's byte-addressed stack. */
typedef struct {
    Function *fn;
    Closure  *closure;   /* captured state, when executing a closure; else NULL */
    uint32_t  ip;
    size_t    base;      /* byte offset of R[0] */
    size_t    ret_base;  /* caller's byte offset for results */
} Frame;

typedef struct {
    char message[512];
    char trace[2048]; /* copied names/PCs; independent of code/program lifetime */
} VMError;

typedef struct {
    uint8_t *globals;     /* byte-addressed */
    size_t   global_size; /* bytes */
    uint8_t *stack;       /* byte-addressed */
    size_t   stack_cap;   /* bytes */
    Frame    frames[VM_FRAMES_MAX];
    int      frame_count;
    DropSchema *schema;
    NativeHost host;
    NativeBinding *bindings;
    size_t binding_count;
    Arena    arena;       /* optional host/internal arena; script selection disabled */
    RuntimeContext runtime;
    _Atomic uintptr_t owner;
    unsigned entry_depth;
    Function *program;
    Function *worker; /* non-null: isolated checked entry, no top-level execution */
    bool worker_handoff; /* one-shot owned entry through VMWorkerTask */
    bool root_ran;
    BytecodeStorage *storage;
    void *deferred_callbacks; /* private Callback finalizers awaiting a safe host boundary */
    VMError error;
    VMError *active_error;
} VM;

void vm_init(VM *vm, size_t global_size, const NativeHost *host);
void vm_free(VM *vm);
/* Fails without mutation if any invocation is active, including on this thread. */
bool vm_close(VM *vm);

/* Bind once, without executing top-level code. Managed artifact code remains
   alive until vm_close even if the Image/BytecodeProgram wrapper is freed.
   NativeHost resources remain host-owned and must outlive the VM. */
int vm_prepare(VM *vm, Function *program, VMError *error);
/* Prepare an unused VM for one capture-free worker with inline arguments and
   results. Validates artifact-owned contracts and initializes only immutable
   function dependencies, without running program entry. Managed inputs,
   captures and native contracts require later ownership/publication support. */
int vm_prepare_worker(VM *vm, Function *program, Function *worker, VMError *error);
int vm_call_worker(VM *vm, const void *arguments, size_t argument_bytes,
                   void *result, size_t result_capacity, VMError *error);
/* Invoke a borrowed Function or Closure using its concrete Oby parameter-byte
   layout (not a C struct layout). Input size must match exactly; result capacity
   must accommodate result_bytes. Outputs are written only after success.
   Move parameters transfer to the VM only after entry is accepted. A returned
   owned value belongs to the host. Arguments/closure must stay valid through
   the call. Same-thread nested calls are supported; cross-thread concurrent
   entry is rejected, and an idle VM may migrate between threads. */
int vm_call(VM *vm, Obj *callable, const void *arguments, size_t argument_bytes,
             void *result, size_t result_capacity, VMError *error);
/* Observe only from the owning thread or while idle under host synchronization. */
const VMError *vm_last_error(const VM *vm);

/* Execute the top-level program (a compiled `Function`). Returns 0 on success,
   non-zero on a VM error. */
int vm_run(VM *vm, Function *program);
/* Execute a serialized artifact using caller-supplied native implementations. */
int image_run(const unsigned char *data, size_t len, const NativeHost *host);

#endif // OBY_VM_H

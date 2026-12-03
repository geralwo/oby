#ifndef OBY_WORKER_H
#define OBY_WORKER_H
#include "vm/vm.h"

typedef struct VMWorkerTask VMWorkerTask;
typedef struct VMWorkerResult VMWorkerResult;

/* Trusted compiler/host boundary, not a way to assert alias safety in Oby.
   A compiler caller must first prove the source handoffs; a host must supply
   exclusively owned, correctly typed graphs with no external aliases. Input
   slots use the concrete parameter sizes (not a C struct's padding).
   Success consumes managed owner slots and closure_source, clearing them;
   inline inputs and immutable Function code are copied. Failure consumes none.
   Publication to another thread requires ordinary host synchronization. */
VMWorkerTask *vm_worker_task_create(Function *program, Obj **closure_source,
                                    void *const *inputs, size_t count, VMError *error);
/* Exactly one run, possibly on a different host thread. Inputs are destroyed
   on failure or cancellation; move parameters belong to the VM after entry. */
int vm_worker_task_run(VMWorkerTask *task, VMError *error);
/* Transfer the successful result handle once. It pins the artifact and owns
   the value until released, independently of task/frontend/image lifetimes. */
VMWorkerResult *vm_worker_task_take_result(VMWorkerTask *task);
/* False while running. Coordinate lifetime with users of the task pointer. */
bool vm_worker_task_close(VMWorkerTask *task);
const void *vm_worker_result_data(const VMWorkerResult *result);
size_t vm_worker_result_size(const VMWorkerResult *result);
void vm_worker_result_release(VMWorkerResult *result);
/* Adopt into a VM retaining the same artifact. No allocation or copy of the
   managed graph; the result handle stops owning the value after success. */
int vm_worker_result_adopt(VMWorkerResult *result, BytecodeStorage *storage,
                            void *output, size_t size, VMError *error);
#endif

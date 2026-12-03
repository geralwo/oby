#ifndef OBY_VM_THREAD_H
#define OBY_VM_THREAD_H
#include "vm/worker.h"
Obj *vm_thread_start(Function *program, Obj **callable, void *const *inputs, size_t count, VMError *error);
int vm_thread_join(Obj *thread, BytecodeStorage *storage, void *output, size_t size, uint32_t drop, VMError *error);
/* Worker failure becomes outcome data; admission/OS/allocation errors still
   fail the operation. Join and join_result share the same one-shot claim. */
Obj *vm_thread_join_result(Obj *thread, BytecodeStorage *storage, size_t size, uint32_t drop, VMError *error);
int vm_thread_outcome_ok(Obj *outcome, int32_t *output, VMError *error);
String *vm_thread_outcome_text(Obj *outcome, bool trace, VMError *error);
int vm_thread_outcome_value(Obj *outcome, BytecodeStorage *storage, void *output, size_t size, uint32_t drop, VMError *error);
#endif

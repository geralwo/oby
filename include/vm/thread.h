#ifndef OBY_VM_THREAD_H
#define OBY_VM_THREAD_H
#include "vm/worker.h"
Obj *vm_thread_start(Function *program, Obj **callable, void *const *inputs, size_t count, VMError *error);
int vm_thread_join(Obj *thread, BytecodeStorage *storage, void *output, size_t size, uint32_t drop, VMError *error);
#endif

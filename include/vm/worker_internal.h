#ifndef OBY_WORKER_INTERNAL_H
#define OBY_WORKER_INTERNAL_H
#include "vm/vm.h"
/* Private task entry. Callers must hold the committed input/closure owners. */
/* C-owned callback arguments are scoped borrows, never ownership handoffs.
   2 means the callable lacks a foreign-thread contract; 1 is setup failure. */
int vm_prepare_callback(VM *vm, Function *program, Function *callback, VMError *error);
int vm_prepare_handoff(VM *vm, Function *program, Function *worker, VMError *error);
int vm_call_handoff(VM *vm, Obj *callable, const void *arguments, size_t argument_bytes,
                    void *result, size_t result_capacity, bool *entered, VMError *error);
#endif

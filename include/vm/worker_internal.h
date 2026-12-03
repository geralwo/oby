#ifndef OBY_WORKER_INTERNAL_H
#define OBY_WORKER_INTERNAL_H
#include "vm/vm.h"
/* Private task entry. Callers must hold the committed input/closure owners. */
int vm_prepare_handoff(VM *vm, Function *program, Function *worker, VMError *error);
int vm_call_handoff(VM *vm, Obj *callable, const void *arguments, size_t argument_bytes,
                    void *result, size_t result_capacity, bool *entered, VMError *error);
#endif

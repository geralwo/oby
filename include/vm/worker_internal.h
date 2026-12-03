#ifndef OBY_WORKER_INTERNAL_H
#define OBY_WORKER_INTERNAL_H
#include "vm/vm.h"
/* Private task entry. Callers must hold the committed input/closure owners. */
int vm_prepare_handoff(VM *vm, Function *program, Function *worker, VMError *error);
int vm_call_handoff(VM *vm, Obj *callable, const void *arguments, size_t argument_bytes,
                    void *result, size_t result_capacity, bool *entered, VMError *error);
/* Private synchronous entry while a resource owns the protected data. The
   operation must have the verified one-parameter scoped-borrow contract. */
int vm_call_scoped(VM *vm, Obj *callable, void *data, size_t size, uint32_t transfer, uint32_t drop,
                   void *result, size_t result_capacity, VMError *error);
typedef struct { void *data; size_t size; uint32_t transfer, drop; } VMScopedBorrow;
/* Resource implementations hold every supplied borrow through this call. */
int vm_call_scoped_many(VM *vm, Obj *callable, const VMScopedBorrow *borrows, size_t count,
                        void *result, size_t result_capacity, VMError *error);
int vm_validate_owned_value(Function *context, const void *value, size_t size,
                             uint32_t transfer, uint32_t drop, VMError *error);
#endif

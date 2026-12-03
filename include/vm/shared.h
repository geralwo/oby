#ifndef OBY_SHARED_H
#define OBY_SHARED_H
#include "vm/vm.h"
/* Adoption commits only after validation/allocation succeed. Each clone is a
   distinct owner wrapper; ordinary aliases do not increment the control refs. */
Obj *vm_shared_create(Function *type_owner, void *source, size_t size, uint32_t transfer, uint32_t drop, VMError *error);
Obj *vm_shared_clone(Obj *value, BytecodeStorage *storage, VMError *error);
bool vm_shared_valid(Obj *value, BytecodeStorage *storage);
int vm_shared_with_lock(VM *vm, Obj *value, Obj *operation, void *result, size_t capacity, VMError *error);
int vm_shared_with_locks(VM *vm, Obj *const *values, size_t count, Obj *operation,
                         void *result, size_t capacity, VMError *error);
#endif

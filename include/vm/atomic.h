#ifndef OBY_ATOMIC_H
#define OBY_ATOMIC_H
#include "vm/vm.h"
#include "interface/atomic.h"
Obj *vm_atomic_create(Function *context, size_t width, uint64_t initial, VMError *error);
Obj *vm_atomic_clone(Obj *value, BytecodeStorage *storage, VMError *error);
bool vm_atomic_valid(Obj *value, BytecodeStorage *storage);
/* Bits occupy the low width bytes. Arithmetic wraps to that width. Every
   operation is sequentially consistent; compare-exchange is strong and reports
   both the observed bits and success so the language API can select its result. */
int vm_atomic_apply(Obj *value, BytecodeStorage *storage, size_t width, VMAtomicOperation operation,
                     uint64_t operand, uint64_t expected, uint64_t *observed, bool *exchanged, VMError *error);
#endif

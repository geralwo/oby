#ifndef OBY_CANCELLATION_H
#define OBY_CANCELLATION_H
#include "vm/vm.h"
Obj *vm_cancellation_source(Function *context, VMError *error);
Obj *vm_cancellation_clone(Obj *value, BytecodeStorage *storage, VMError *error);
Obj *vm_cancellation_token(Obj *source, BytecodeStorage *storage, VMError *error);
bool vm_cancellation_valid(Obj *value, BytecodeStorage *storage);
int vm_cancellation_request(Obj *source, BytecodeStorage *storage, VMError *error);
int vm_cancellation_query(Obj *value, BytecodeStorage *storage, bool *cancelled, VMError *error);
#endif

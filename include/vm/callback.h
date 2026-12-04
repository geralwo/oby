#ifndef OBY_VM_CALLBACK_H
#define OBY_VM_CALLBACK_H
#include "vm/vm.h"
#include "core/string.h"
/* On success adopts and clears an owned Closure slot. Function constants are
   retained through the artifact. Failure leaves the source unchanged. */
Obj *vm_callback_new(VM *vm, Obj **source, const char *signature, uint32_t drop, VMError *error);
void (*vm_callback_pointer(Obj *callback, VMError *error))(void);
String *vm_callback_text(Obj *callback, bool trace, VMError *error);
bool vm_callback_drain(VM *vm);
#endif

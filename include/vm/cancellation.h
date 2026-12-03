#ifndef OBY_CANCELLATION_H
#define OBY_CANCELLATION_H
#include "vm/vm.h"
#include "core/wait.h"
Obj *vm_cancellation_source(Function *context, VMError *error);
Obj *vm_cancellation_clone(Obj *value, BytecodeStorage *storage, VMError *error);
Obj *vm_cancellation_token(Obj *source, BytecodeStorage *storage, VMError *error);
bool vm_cancellation_valid(Obj *value, BytecodeStorage *storage);
int vm_cancellation_request(Obj *source, BytecodeStorage *storage, VMError *error);
int vm_cancellation_query(Obj *value, BytecodeStorage *storage, bool *cancelled, VMError *error);
/* Private wait registration. Initialize to zero and keep event alive through
   unregister. Registration retains the state and preserves pre-wait signals. */
typedef struct CancellationRegistration {
    void *control;
    WaitEvent *event;
    struct CancellationRegistration *previous, *next;
} CancellationRegistration;
int vm_cancellation_register(Obj *value, BytecodeStorage *storage, CancellationRegistration *registration,
                              WaitEvent *event, VMError *error);
bool vm_cancellation_registered_query(const CancellationRegistration *registration);
void vm_cancellation_unregister(CancellationRegistration *registration);
#endif

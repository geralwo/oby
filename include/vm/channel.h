#ifndef OBY_CHANNEL_H
#define OBY_CHANNEL_H
#include "vm/vm.h"
typedef enum { VM_CHANNEL_OK, VM_CHANNEL_CLOSED, VM_CHANNEL_CANCELLED, VM_CHANNEL_FULL, VM_CHANNEL_EMPTY } VMChannelStatus;
Obj *vm_channel_create(Function *context, int64_t capacity, size_t size, uint32_t transfer, uint32_t drop, VMError *error);
Obj *vm_channel_clone(Obj *value, BytecodeStorage *storage, VMError *error);
bool vm_channel_valid(Obj *value, BytecodeStorage *storage);
int vm_channel_close(Obj *value, BytecodeStorage *storage, VMError *error);
int vm_channel_layout(Obj *value, BytecodeStorage *storage, size_t *size, uint32_t *drop, VMError *error);
/* A returned send outcome commits ownership: the queue owns an accepted value;
   an unsuccessful outcome owns the unsent value. Infrastructure failure leaves
   source unchanged. Null token means no cancellation; try_only never waits. */
Obj *vm_channel_send(Obj *value, BytecodeStorage *storage, void *source, Obj *token, bool try_only, VMError *error);
Obj *vm_channel_receive(Obj *value, BytecodeStorage *storage, Obj *token, bool try_only, VMError *error);
int vm_channel_result_status(Obj *value, BytecodeStorage *storage, VMChannelStatus *status, VMError *error);
int vm_channel_result_take(Obj *value, BytecodeStorage *storage, bool unsent, void *output,
                            size_t size, uint32_t drop, VMError *error);
#endif

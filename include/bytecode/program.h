#ifndef OBY_BYTECODE_PROGRAM_H
#define OBY_BYTECODE_PROGRAM_H
#include "bytecode/function.h"
#include "core/array.h"
/* A self-contained bytecode artifact, independent of frontend/VM lifetimes. */
typedef struct {
    Function *main;
    size_t global_size;
    Array *functions;
    DropSchema *schema;
    NativeImports *imports;
    BytecodeStorage *storage;
} BytecodeProgram;
/* Success adopts functions/schema/imports and copies the pointer table.
   Failure leaves ownership with the caller. */
BytecodeStorage *bytecode_storage_create(Function *const *functions, size_t count,
                                         size_t global_size, DropSchema *schema, NativeImports *imports);
BytecodeStorage *bytecode_storage_retain(BytecodeStorage *storage);
void bytecode_storage_release(BytecodeStorage *storage);
bool bytecode_storage_contains(const BytecodeStorage *storage, const Function *function);
bool bytecode_storage_owns_constant(const BytecodeStorage *storage, const Obj *value);
size_t bytecode_storage_global_size(const BytecodeStorage *storage);
void bytecode_program_free(BytecodeProgram *program);
#endif

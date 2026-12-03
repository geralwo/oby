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
} BytecodeProgram;
void bytecode_program_free(BytecodeProgram *program);
#endif

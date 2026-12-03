#ifndef OBY_BYTECODE_BACKEND_H
#define OBY_BYTECODE_BACKEND_H
#include "compiler/sema.h"
#include "bytecode/program.h"
/* This target lowers checked language semantics into the bytecode contract. */
BytecodeProgram *bytecode_generate(Sema *sema, Arena *arena);
#endif

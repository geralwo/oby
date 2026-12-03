#ifndef OBY_DISASM_H
#define OBY_DISASM_H

#include <stdio.h>
#include "bytecode/function.h"

/* Print a listing of `fn` to `out`: a header line, then one line per
   instruction with its operands decoded per opcode and the constant pool
   annotated. The format is pinned by `tests/disasm_test.c` — it is what makes
   a codegen change reviewable, so it is meant to be diffed.

   The disassembler reads the P-ISA only; it knows nothing about the VM's
   execution state. */
void disasm_function(FILE *out, const Function *fn);

#endif // OBY_DISASM_H

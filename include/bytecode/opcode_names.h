#ifndef OBY_OPCODE_NAMES_H
#define OBY_OPCODE_NAMES_H

#include "bytecode/opcode.h"

/* The mnemonic for `op`, for the disassembler and the `-DVM_STATS` histogram.
   The table is indexed by the enum, so it cannot drift out of order; a missing
   entry is a compile error (the array is sized by `OP_COUNT`). */
const char *opcode_name(OpCode op);

#endif // OBY_OPCODE_NAMES_H

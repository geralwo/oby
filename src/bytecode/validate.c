#include <stdlib.h>
#include <limits.h>
#include "bytecode/opcode.h"
#include "interface/atomic.h"
bool bytecode_validate(const Instruction *code, size_t words) {
    if ((!code && words) || words == SIZE_MAX) return false;
    unsigned char *starts = calloc(words + 1, 1);
    if (!starts) return false;
    bool valid = true;
    for (size_t pc = 0; pc < words;) {
        Instruction ins = code[pc]; OpCode op = OP_GET(ins);
        size_t width = opcode_words(op);
        if (op >= OP_COUNT || width > words - pc) { valid = false; break; }
        if (op == OP_ATOMIC_NEW || op == OP_ATOMIC_VALUE) {
            size_t bytes = OP_C(ins);
            if ((bytes != 1 && bytes != 2 && bytes != 4 && bytes != 8) ||
                (op == OP_ATOMIC_NEW ? OP_N(ins) != 0 : OP_N(ins) > VM_ATOMIC_FETCH_SUB)) { valid = false; break; }
        } else if (op == OP_ATOMIC_CLONE && (OP_C(ins) || OP_N(ins))) { valid = false; break; }
        if ((op == OP_CHANNEL_SEND || op == OP_CHANNEL_RECEIVE) && (OP_C(ins) > 1 || OP_N(ins))) { valid = false; break; }
        if (op == OP_CHANNEL_TAKE && (!OP_C(ins) || OP_N(ins) > 1)) { valid = false; break; }
        starts[pc] = 1;
        if (width == 2) {
            Instruction payload = code[pc + 1];
            OpCode base = opcode_base(op);
            bool offset = base == OP_GETFIELD || base == OP_SETFIELD || base == OP_LOADREF ||
                base == OP_STOREREF || base == OP_SETGLOBAL_TAGGED || base == OP_PTROFFSET || base == OP_ADDRFIELD;
            bool only_offset = base == OP_PTROFFSET || base == OP_ADDRFIELD;
            if ((!offset && WIDE_OFFSET(payload)) || (only_offset && WIDE_SIZE(payload)) ||
                ((base == OP_GETGLOBAL || base == OP_SETGLOBAL || base == OP_MOVEN || base == OP_GETFIELD ||
                  base == OP_SETFIELD || base == OP_LOADREF || base == OP_STOREREF || base == OP_EQPACKED ||
                  base == OP_NEPACKED || base == OP_APPEND) && OP_N(ins)) ||
                ((base == OP_GETFIELD || base == OP_LOADREF || base == OP_STOREREF ||
                  base == OP_PTROFFSET || base == OP_ADDRFIELD || base == OP_GETUPVAL) && OP_C(ins)) ||
                ((base == OP_SETFIELD || base == OP_SETGLOBAL_TAGGED || base == OP_ZERO || base == OP_RETURN || base == OP_NEWARRAY) && OP_B(ins))) {
                valid = false; break;
            }
        }
        pc += width;
    }
    starts[words] = 1;
    for (size_t pc = 0; valid && pc < words; pc += opcode_words(OP_GET(code[pc]))) {
        OpCode op = OP_GET(code[pc]);
        if (op == OP_JMP) {
            int64_t target = (int64_t)pc + 1 + OP_SBX(code[pc]);
            if (target < 0 || (uint64_t)target > words || !starts[target]) valid = false;
        } else if (op == OP_TEST || op == OP_TEST_WIDE_SKIP) {
            size_t next = pc + 1;
            if (next >= words) valid = false;
            else { size_t width = opcode_words(OP_GET(code[next]));
                size_t target = next + width;
                if (OP_N(code[pc]) > KIND_UINT64 || (op == OP_TEST_WIDE_SKIP ? 2u : 1u) != width || target > words || !starts[target]) valid = false; }
        }
    }
    free(starts); return valid;
}

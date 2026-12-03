#include <stdio.h>
#include "bytecode/disasm.h"
#include "bytecode/opcode_names.h"
#include "core/string.h"

/* The `ValueKind` names, indexed by the enum. */
static const char *const KINDS[] = {
    "tagged", "byte", "int", "float", "int64", "double", "uint", "uint64", "bool", "uint16", "int8",
};

static const char *kind_name(unsigned n) {
    return n < sizeof(KINDS) / sizeof(KINDS[0]) ? KINDS[n] : "?";
}

/* How a creation instruction's `N` reads (`OwnKind`). */
static const char *own_name(unsigned n) {
    switch (n) {
        case OWN_DURABLE: return "durable";
        case OWN_POOLED:  return "pooled";
        case OWN_ARENA:   return "arena";
        case OWN_LOCAL:   return "local";
        default:          return "?";
    }
}

/* A constant, short enough for one line. */
static void print_const(FILE *out, const Function *fn, unsigned bx) {
    if (bx >= fn->const_count) { fprintf(out, "K%u (out of range)", bx); return; }
    const Const *c = &fn->consts[bx];
    switch (c->kind) {
        case CONST_INT:
            fprintf(out, "int %lld", (long long)c->as.i);
            break;
        case CONST_FLOAT:
            fprintf(out, "float %g", c->as.f);
            break;
        case CONST_STRING: {
            size_t n = c->as.str->length;
            fprintf(out, "string \"%.*s%s\"", (int)(n > 24 ? 24 : n),
                    string_data(c->as.str), n > 24 ? "..." : "");
            break;
        }
        case CONST_FUNC:
            fprintf(out, "func %s", c->as.fn->name ? c->as.fn->name : "?");
            break;
        default:
            fprintf(out, "?");
            break;
    }
}

/* One instruction. The operand layout is per opcode (see `bytecode/opcode.h`); the
   groups below are the shapes the VM's handlers read. */
static void print_ins(FILE *out, const Function *fn, size_t at, Instruction ins) {
    OpCode op = OP_GET(ins);
    unsigned a = (unsigned)OP_A(ins);
    unsigned b = (unsigned)OP_B(ins);
    unsigned c = (unsigned)OP_C(ins);
    unsigned n = (unsigned)OP_N(ins);

    fprintf(out, "%5zu  %-13s", at, opcode_name(op));

    if (opcode_is_wide(op)) {
        if (at + 1 >= fn->code_len) { fputs(" <missing payload>\n",out); return; }
        Instruction payload = fn->code[at + 1];
        op = opcode_base(op);
        switch (op) {
        case OP_ZERO: case OP_RETURN: case OP_NEWARRAY: b = WIDE_SIZE(payload); break;
        case OP_GETUPVAL: c = WIDE_SIZE(payload); break;
        case OP_SETGLOBAL_TAGGED: break;
        default: n = WIDE_SIZE(payload); break;
        }
        if (op == OP_GETFIELD || op == OP_LOADREF || op == OP_STOREREF || op == OP_PTROFFSET || op == OP_ADDRFIELD) c = WIDE_OFFSET(payload);
        if (op == OP_SETFIELD) b = WIDE_OFFSET(payload);
    }
    switch (op) {
        case OP_HALT:
        case OP_COLLECT:
        case OP_TEMP_MARK:
        case OP_TEMP_REWIND:
            break;

        case OP_JMP:
            fprintf(out, "-> %d", (int)at + 1 + (int)OP_SBX(ins));
            break;

        case OP_LOADK:
            fprintf(out, "R%-4u K%-4u %-7s ; ", a, (unsigned)OP_BX(ins), kind_name(n));
            print_const(out, fn, (unsigned)OP_BX(ins));
            break;

        case OP_LOADNIL:
        case OP_ARRAY_FIXED:
        case OP_PROMOTE:
            fprintf(out, "R%u", a);
            break;

        case OP_RELEASE:
            fprintf(out, "R%u%s", a, b ? ", drop" : "");
            break;

        case OP_MOVE:
            fprintf(out, "R%u, R%u", a, b);
            break;

        case OP_ZERO:
            fprintf(out, "R%u, %u bytes", a, b);
            break;

        case OP_MOVEN:
            fprintf(out, "R%u, R%u, %u bytes", a, b, n);
            break;

        case OP_ADDRLOCAL:
            fprintf(out, "R%u, &R%u", a, b); break;
        case OP_ADDRGLOBAL:
            fprintf(out, "R%u, &G%u", a, (unsigned)OP_BX(ins)); break;
        case OP_ADDRUPVAL:
            fprintf(out, "R%u, &upvalue[%u]", a, b); break;
        case OP_ADDRFIELD: case OP_PTROFFSET:
            fprintf(out, "R%u, R%u + %u bytes", a, b, c); break;
        case OP_ADDRINDEX:
            fprintf(out, "R%u, &R%u[R%u]", a, b, c); break;
        case OP_LOADREF:
            fprintf(out, "R%u, *(R%u + %u), %u bytes", a, b, c, n); break;
        case OP_STOREREF:
            fprintf(out, "*(R%u + %u), R%u, %u bytes", a, c, b, n); break;

        case OP_GETGLOBAL:
        case OP_SETGLOBAL:
            fprintf(out, "R%u, G%-4u %u bytes", a, (unsigned)OP_BX(ins), n);
            break;

        case OP_SETGLOBAL_TAGGED:
            fprintf(out, "R%u, G%u  ; %s", a, opcode_is_wide(OP_GET(ins)) ? WIDE_OFFSET(fn->code[at+1]) : (unsigned)OP_B(ins), n ? "owned" : "shared");
            break;

        case OP_MOVE_GLOBAL:
            fprintf(out, "R%u, G%u", a, (unsigned)OP_BX(ins));
            break;

        case OP_TAKE_ARG:
        case OP_MANUAL_OBJECT:
            fprintf(out, "R%u", a);
            break;

        case OP_ADD_INT:
        case OP_SUB_INT:
        case OP_MUL_INT:
        case OP_DIV_INT:
        case OP_MOD_INT:
        case OP_ADD_FLOAT:
        case OP_SUB_FLOAT:
        case OP_MUL_FLOAT:
        case OP_DIV_FLOAT:
        case OP_BAND:
        case OP_BOR:
        case OP_BXOR:
        case OP_SHL:
        case OP_SHRU:
        case OP_SAR:
        case OP_EQ:
        case OP_NE:
        case OP_LT:
        case OP_GT:
        case OP_LE:
        case OP_GE:
            fprintf(out, "R%u, R%u, R%u  ; %s", a, b, c, kind_name(n));
            break;

        case OP_NEG_INT:
        case OP_NEG_FLOAT:
        case OP_BNOT:
            fprintf(out, "R%u, R%u  ; %s", a, b, kind_name(n));
            break;

        case OP_NOT:
        case OP_TEST:
        case OP_TEST_WIDE_SKIP:
            fprintf(out, "R%u  ; %s", a, kind_name(n));
            if (op == OP_TEST_WIDE_SKIP) fputs(" ; skip 2 words",out);
            break;

        case OP_EQPACKED:
        case OP_NEPACKED:
            fprintf(out, "R%u, R%u, R%u  ; %u bytes", a, b, c, n);
            break;

        case OP_GETFIELD:
            fprintf(out, "R%u, R%u+%u  ; %u bytes", a, b, c, n);
            break;

        case OP_SETFIELD:
            fprintf(out, "R%u+%u, R%u  ; %u bytes", a, b, c, n);
            break;

        case OP_NEWOBJ:
            fprintf(out, "R%u, %u bytes  ; %s", a, (unsigned)OP_BX(ins), own_name(n));
            break;

        case OP_NEWARRAY:
            fprintf(out, "R%u, elem %u, cap %u  ; %s", a, b, c, own_name(n));
            break;

        case OP_APPEND:
            fprintf(out, "R%u, R%u  ; %u bytes", a, b, n);
            break;

        case OP_GETINDEX:
            fprintf(out, "R%u, R%u[R%u]", a, b, c);
            break;

        case OP_SETINDEX:
            fprintf(out, "R%u[R%u], R%u", a, b, c);
            break;

        case OP_ARRAY_SWAP:
            fprintf(out, "R%u, R%u, R%u", a, b, c);
            break;

        case OP_ARRAY_BORROW:
            fprintf(out, "R%u  ; %s", a, b ? "begin" : "end");
            break;

        case OP_ARRAY_POP:
            fprintf(out, "R%u, R%u", a, b);
            break;

        case OP_ADOPT:
            if ((n & 0x0f) == ADOPT_LAST) fprintf(out, "R%u[last], R%u", a, b);
            else if ((n & 0x0f) == ADOPT_ELEMENT) fprintf(out, "R%u[R%u], R%u", a, c, b);
            else fprintf(out, "R%u+%u, R%u", a, c, b);
            if (n & ADOPT_IF_RETURN_OWNED) fputs("  ; if caller owns contents", out);
            break;

        case OP_ARRAY_INSERT:
        case OP_ARRAY_REMOVE:
        case OP_ARRAY_REPEAT:
            fprintf(out, "R%u, R%u, R%u", a, b, c);
            break;

        case OP_THREAD_SPAWN:
            fprintf(out, "R%u, R%u, %u inputs", a, b, c);
            break;
        case OP_THREAD_JOIN:
        case OP_THREAD_OUTCOME_VALUE:
            fprintf(out, "R%u, R%u, %u result bytes", a, b, c);
            break;
        case OP_THREAD_JOIN_RESULT:
            fprintf(out, "R%u, R%u, R%u layout", a, b, c);
            break;
        case OP_THREAD_OUTCOME_OK:
        case OP_THREAD_OUTCOME_ERROR:
        case OP_THREAD_OUTCOME_TRACE:
            fprintf(out, "R%u, R%u", a, b);
            break;
        case OP_CALL:
            fprintf(out, "R%u, %u args  ; %s", a, b, own_name(n));
            if (c == CALL_RESULT_OWN_CONTENTS) fputs(", owns contents", out);
            if (c == CALL_RESULT_INHERIT_CONTENTS) fputs(", inherits contents ownership", out);
            break;

        case OP_CALLNATIVE: {
            const char *name = fn->imports && b < fn->imports->count ? fn->imports->items[b].name : NULL;
            fprintf(out, "R%u, %s, %u bytes  ; %s", a, name ? name : "?", c,
                    own_name(n));
            if (fn->imports && b < fn->imports->count && fn->imports->items[b].abi_hash)
                fprintf(out, ", ABI %016llx", (unsigned long long)fn->imports->items[b].abi_hash);
            break;
        }

        case OP_RETURN:
            fprintf(out, "R%u, %u bytes  ; %s", a, b, n ? "tagged" : "packed");
            if (c) fputs(", owned result", out);
            break;

        case OP_SCOPE_ENTER:
        case OP_SCOPE_LEAVE:
            break;
        case OP_KEEP_SCOPE:
            fprintf(out, "R%u, depth %u", a, b);
            break;

        case OP_CONV:
            fprintf(out, "R%u, R%u  ; %s -> %s", a, b, kind_name(c), kind_name(n));
            break;

        case OP_GETUPVAL:
            fprintf(out, "R%u, up%u  ; %u bytes", a, b, c);
            break;

        case OP_CLOSURE:
            fprintf(out, "R%u, K%u, R%u  ; %s", a, (unsigned)OP_BX(ins), c,
                    own_name(n));
            break;

        default:
            fprintf(out, "A=%u B=%u C=%u N=%u", a, b, c, n);
            break;
    }
    fputc('\n', out);
}

void disasm_function(FILE *out, const Function *fn) {
    fprintf(out, "; %s  frame=%zu  code=%zu  params=%d\n",
            fn->name ? fn->name : "?", fn->frame_size, fn->code_len,
            fn->param_count);
    for (size_t i = 0; i < fn->code_len; i += opcode_words(OP_GET(fn->code[i])))
        print_ins(out, fn, i, fn->code[i]);
}

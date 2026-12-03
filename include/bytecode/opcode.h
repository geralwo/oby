#ifndef OBY_OPCODE_H
#define OBY_OPCODE_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

/*
 * A 64-bit fixed-width instruction. Byte offsets need 16 bits, so operands are
 * packed as
 *   op:8 | A:16 | B:16 | C:16 | N:8
 * where N is a size class / auxiliary field. The `ABx` form puts a 32-bit
 * operand in B+C.
 *
 * Packed values (byte, int, float, ...) live on the stack as raw bytes; a
 * tagged value (String, Array, {}, function, closure, null) is a pointer to
 * its `Obj` — null is NULL. Instructions that touch packed data carry a
 * `ValueKind` in N (or C, for OP_CONV).
 *
 * Cleanup uses DROP_TYPED/DROP_IF and shared static destruction schemas.
 * Legacy scope/pool/adoption opcode numbers are reserved, not emitted.
 */
typedef uint64_t Instruction;

/* How a stack value is stored. */
typedef enum {
    KIND_TAGGED  = 0,   /* a pointer to an `Obj` (8 bytes) */
    KIND_BYTE    = 1,   /* 1 byte  */
    KIND_INT32   = 2,   /* 4 bytes, signed integer */
    KIND_FLOAT32 = 3,   /* 4 bytes, IEEE-754 */
    KIND_INT64   = 4,   /* 8 bytes, signed integer */
    KIND_FLOAT64 = 5,   /* 8 bytes, IEEE-754 */
    KIND_UINT32  = 6,   /* 4 bytes, unsigned integer */
    KIND_UINT64  = 7,   /* 8 bytes, unsigned integer */
} ValueKind;

/* Legacy storage classifications retained in instruction/host interfaces.
   Script code uses ordinary heap allocation and generated typed cleanup. */
typedef enum {
    OWN_DURABLE = 0,    /* plain heap: the script owns it, nothing reclaims it */
    OWN_POOLED  = 1,    /* reserved legacy temporary classification */
    OWN_ARENA   = 2,    /* the frame arena: reclaimed by its reset */
    OWN_LOCAL   = 3,    /* reserved legacy local classification */
} OwnKind;

typedef enum {
    ADOPT_FIELD,       /* C is a field offset */
    ADOPT_ELEMENT,     /* R[C] is an array index */
    ADOPT_LAST,        /* use the array's last occupied slot */
    ADOPT_CAPTURE,     /* C is the byte offset of a closure capture */
    ADOPT_IF_RETURN_OWNED = 0x80,
    ADOPT_PERSISTENT_FIELD = 0x40,
    ADOPT_INTO_OWNED_FIELD = 0x20,
    ADOPT_FIELD_OWNS_ELEMENTS = 0x10,
} AdoptKind;

typedef enum {
    CALL_RESULT_DEFAULT,
    CALL_RESULT_OWN_CONTENTS,
    CALL_RESULT_INHERIT_CONTENTS,
} CallResultContents;

typedef enum {
    OP_HALT = 0,
    OP_SCOPE_ENTER,
    OP_SCOPE_LEAVE,
    OP_KEEP_SCOPE, /* A: value, B: destination lexical depth */
    OP_LOADK,       /* A Bx N: R[A] = K[Bx] as kind N */
    OP_LOADNIL,     /* A    : R[A] = null */
    OP_ZERO,        /* A B  : zero B bytes at R[A] */
    OP_DROP_TYPED,  /* A Bx: destroy R[A] as type Bx */
    OP_DROP_IF,     /* A B C: destroy R[A] as type C when byte R[B] is set */
    OP_STORE_DROP,  /* metadata following a store: C is the static destructor id */
    OP_EXTRACT_FIELD, /* A B C: R[A] = R[B].field[C]; clear field */
    OP_EXTRACT_INDEX, /* A B C: R[A] = R[B][R[C]]; clear element */
    OP_EXTRACT_UPVAL, /* A B: extract and clear captured owning slot B */
    OP_MOVE,        /* A B  : R[A] = R[B] (one tagged value) */
    OP_MOVEN,       /* A B N: copy N bytes from R[B] to R[A] */
    OP_GETGLOBAL,   /* A Bx N: copy N bytes from G[Bx] to R[A] */
    OP_SETGLOBAL,   /* A Bx N: copy N bytes from R[A] to G[Bx] */
    OP_ADD_INT,     /* A B C N: R[A] = R[B] + R[C], kind N */
    OP_SUB_INT,     /* A B C N */
    OP_MUL_INT,     /* A B C N */
    OP_DIV_INT,     /* A B C N: integer division; zero divisor is a runtime error */
    OP_MOD_INT,     /* A B C N: integer remainder; zero divisor is a runtime error */
    OP_ADD_FLOAT,   /* A B C N */
    OP_SUB_FLOAT,   /* A B C N */
    OP_MUL_FLOAT,   /* A B C N */
    OP_DIV_FLOAT,   /* A B C N */
    OP_NEG_INT,     /* A B N: R[A] = -R[B] */
    OP_NEG_FLOAT,   /* A B N */
    OP_BAND,        /* A B C N: R[A] = R[B] & R[C], kind N */
    OP_BOR,         /* A B C N */
    OP_BXOR,        /* A B C N */
    OP_SHL,         /* A B C N: R[A] = R[B] << R[C]; C is a 64-bit count */
    OP_SHRU,        /* A B C N: logical (unsigned) right shift */
    OP_SAR,         /* A B C N: arithmetic (signed) right shift */
    OP_BNOT,        /* A B N: R[A] = ~R[B] */
    OP_EQ,          /* A B C N: R[A] = (R[B] == R[C]) as int32, kind N */
    OP_NE,          /* A B C N */
    OP_LT,          /* A B C N */
    OP_GT,          /* A B C N */
    OP_LE,          /* A B C N */
    OP_GE,          /* A B C N */
    OP_EQPACKED,    /* A B C N: R[A] = (R[B] == R[C]) as int32, N bytes */
    OP_NEPACKED,    /* A B C N */
    OP_NOT,         /* A B N: R[A] = !R[B] as int32 */
    OP_JMP,         /* Bx   : pc += sBx */
    OP_TEST,        /* A N  : if R[A] is truthy, skip the next instruction */
    OP_GETFIELD,    /* A B C N: copy N bytes from R[B].field[C] to R[A] */
    OP_SETFIELD,    /* A B C N: copy N bytes from R[C] to R[A].field[B] */
    OP_NEWSTRING,   /* A: initialized empty manually managed string */
    OP_NEWOBJ,      /* A Bx N: R[A] = new object with Bx fields; N reserved */
    OP_NEWARRAY,    /* A B C N: R[A] = new array, element size B, capacity C; N reserved */
    OP_APPEND,      /* A B N: append N bytes from R[B] to the array at R[A] */
    OP_GETINDEX,    /* A B C: R[A] = arr(R[B])[R[C]]; C is an int32 index */
    OP_SETINDEX,    /* A B C: arr(R[A])[R[B]] = R[C]; B is an int32 index */
    OP_ARRAY_POP,    /* A B  : R[B] = pop(arr(R[A])); heap arrays only */
    OP_ARRAY_INSERT, /* A B C: insert R[C] into arr(R[A]) at int32 index R[B] */
    OP_ARRAY_REMOVE, /* A B C: R[C] = remove(arr(R[A]), int32 index R[B]) */
    OP_ARRAY_FIXED,  /* A: mark arr(R[A]) as fixed (cannot be resized) */
    OP_ARRAY_REPEAT, /* A B C: append R[C] to arr(R[A]), int32 R[B] times */
    OP_CALL,        /* A B C N: call R[A] with B args at R[A+8..]; C = result
                       contents policy, N = result slot ownership */
    OP_CALLNATIVE,  /* A B C N: R[A] = native[B](R[A..]); C is the argument block
                       size (the alias guard's bound), N reserved the result */
    OP_RETURN,      /* A B C N: return B bytes from R[A]; C = owned result, N = tagged */
    OP_CONV,        /* A B C N: R[A] = convert R[B] from kind C to kind N */
    OP_GETUPVAL,    /* A B C: copy C bytes from the closure's upvalue B to R[A] */
    OP_CLOSURE,     /* A B C N: R[A] = closure(consts[B].fn), captures from R[C..];
                       N reserved */
    OP_PROMOTE,     /* A    : clear the pooled bit of the tagged value at R[A] */
    OP_RELEASE,     /* A B  : B=0 defers release of a frame-owned value;
                       B=1 drops an explicitly owned value and clears its slot */
    OP_COLLECT,     /*      : reclaim the current frame's pooled values */
    OP_TEMP_MARK,   /*      : save the temporary arena position for a statement */
    OP_TEMP_REWIND, /*      : release arena allocations made since TEMP_MARK */
    OP_ADOPT,       /* A B C N: slot N of R[A] takes the value stored from R[B] */
    OP_SETGLOBAL_TAGGED, /* A B C N: replace G[B] with R[A]; C = drop schema, N = owns */
    OP_TAKE_ARG,    /* reserved legacy parameter adoption */
    OP_MANUAL_OBJECT, /* reserved legacy manual detachment */
    OP_MOVE_GLOBAL, /* A Bx: transfer a tagged global into the current frame */
    OP_ARRAY_SWAP, /* A B C: swap two array positions and their ownership */
    OP_ARRAY_BORROW, /* A B: hold (1) or release (0) a borrow of an array element */
    OP_ADDRLOCAL,   /* A B: address of frame slot B */
    OP_ADDRGLOBAL,  /* A Bx: address of global slot Bx */
    OP_ADDRUPVAL,   /* A B: address of captured slot B */
    OP_ADDRFIELD,   /* A B C: address of object field C in pointer R[B] */
    OP_ADDRINDEX,   /* A B C: address of array element R[C] in R[B] */
    OP_PTROFFSET,   /* A B C: pointer R[B] plus C bytes */
    OP_LOADREF,     /* A B C N: read N bytes from pointer R[B] + C */
    OP_STOREREF,    /* A B C N: write N bytes from R[B] to pointer R[A] + C */
    OP_MOVEN_WIDE,
    OP_GETGLOBAL_WIDE,
    OP_SETGLOBAL_WIDE,
    OP_GETFIELD_WIDE,
    OP_SETFIELD_WIDE,
    OP_LOADREF_WIDE,
    OP_STOREREF_WIDE,
    OP_EQPACKED_WIDE,
    OP_NEPACKED_WIDE,
    OP_APPEND_WIDE,
    OP_PTROFFSET_WIDE,
    OP_ADDRFIELD_WIDE,
    OP_ZERO_WIDE,
    OP_RETURN_WIDE,
    OP_GETUPVAL_WIDE,
    OP_NEWARRAY_WIDE,
    OP_SETGLOBAL_TAGGED_WIDE,
    OP_TEST_WIDE_SKIP, /* A N: TEST with a two-word successor, selected statically */
    OP_THREAD_SPAWN, /* A destination, B callable/argument block, C argument count */
    OP_THREAD_JOIN,  /* A destination, B thread handle, C result bytes */
    OP_THREAD_JOIN_RESULT, /* A outcome, B thread, C register holding size/drop descriptor */
    OP_THREAD_OUTCOME_OK,
    OP_THREAD_OUTCOME_ERROR,
    OP_THREAD_OUTCOME_TRACE,
    OP_THREAD_OUTCOME_VALUE, /* A destination, B outcome, C result bytes */
    OP_SHARED_NEW, /* A handle, B source owner slot, C size/drop descriptor register */
    OP_SHARED_CLONE, /* A new owning wrapper, B handle */
    OP_SHARED_WITH_LOCK, /* A result, B handle/callback block, C result bytes */
    OP_SHARED_WITH_LOCKS, /* A result, B callback/handles block, C handle count */
    OP_ATOMIC_NEW, /* A handle, B initial value slot, C width */
    OP_ATOMIC_CLONE, /* A new owning wrapper, B handle */
    OP_ATOMIC_VALUE, /* A result, B handle/operand block, C width, N operation */
    OP_CANCELLATION_SOURCE,
    OP_CANCELLATION_CLONE,
    OP_CANCELLATION_TOKEN,
    OP_CANCELLATION_REQUEST,
    OP_CANCELLATION_QUERY,
    OP_CHANNEL_NEW,
    OP_CHANNEL_CLONE,
    OP_CHANNEL_CLOSE,
    OP_CHANNEL_SEND, /* A result, B receiver/payload/token block, C try-only */
    OP_CHANNEL_RECEIVE, /* A result, B receiver/token block, C try-only */
    OP_CHANNEL_STATUS,
    OP_CHANNEL_TAKE, /* A value, B result, C value bytes, N unsent */
    OP_COUNT
} OpCode;

#define OP_GET(i)  ((OpCode)((i) & 0xFFu))
#define OP_A(i)    (((i) >> 8)  & 0xFFFFu)
#define OP_B(i)    (((i) >> 24) & 0xFFFFu)
#define OP_C(i)    (((i) >> 40) & 0xFFFFu)
#define OP_N(i)    (((i) >> 56) & 0xFFu)
#define OP_BX(i)   (((i) >> 24) & 0xFFFFFFFFu)
#define OP_SBX(i)  ((int32_t)((i) >> 24))   /* sign-extended 32-bit */

#define INSTR_ABC(op, a, b, c) \
    ((Instruction)(op) | \
     ((Instruction)((uint32_t)(a) & 0xFFFFu) << 8) | \
     ((Instruction)((uint32_t)(b) & 0xFFFFu) << 24) | \
     ((Instruction)((uint32_t)(c) & 0xFFFFu) << 40))
#define INSTR_ABX(op, a, bx) \
    ((Instruction)(op) | \
     ((Instruction)((uint32_t)(a) & 0xFFFFu) << 8) | \
     ((Instruction)((uint32_t)(bx) & 0xFFFFFFFFu) << 24))
#define INSTR_ABCN(op, a, b, c, n) \
    (INSTR_ABC(op, a, b, c) | ((Instruction)((uint32_t)(n) & 0xFFu) << 56))
#define INSTR_ABXN(op, a, bx, n) \
    (INSTR_ABX(op, a, bx) | ((Instruction)((uint32_t)(n) & 0xFFu) << 56))


/* Wide headers retain the original register/flag fields. Their payload holds
   count in low 32 bits and field/pointee offset in high 32 bits. Size/offset
   fields replaced by the payload are zero in the header. SETGLOBAL_TAGGED_WIDE
   uses the low payload word for its destruction schema instead of a byte count. */
#define WIDE_PAYLOAD(count, offset) ((Instruction)(uint32_t)(count) | ((Instruction)(uint32_t)(offset) << 32))
#define WIDE_SIZE(word) ((uint32_t)(word))
#define WIDE_OFFSET(word) ((uint32_t)((word) >> 32))
static inline bool opcode_is_wide(OpCode op) { return op >= OP_MOVEN_WIDE && op <= OP_SETGLOBAL_TAGGED_WIDE; }
static inline size_t opcode_words(OpCode op) { return opcode_is_wide(op) ? 2 : 1; }
static inline OpCode opcode_base(OpCode op) {
    switch (op) {
    case OP_MOVEN_WIDE: return OP_MOVEN;
    case OP_GETGLOBAL_WIDE: return OP_GETGLOBAL;
    case OP_SETGLOBAL_WIDE: return OP_SETGLOBAL;
    case OP_GETFIELD_WIDE: return OP_GETFIELD;
    case OP_SETFIELD_WIDE: return OP_SETFIELD;
    case OP_LOADREF_WIDE: return OP_LOADREF;
    case OP_STOREREF_WIDE: return OP_STOREREF;
    case OP_EQPACKED_WIDE: return OP_EQPACKED;
    case OP_NEPACKED_WIDE: return OP_NEPACKED;
    case OP_APPEND_WIDE: return OP_APPEND;
    case OP_PTROFFSET_WIDE: return OP_PTROFFSET;
    case OP_ADDRFIELD_WIDE: return OP_ADDRFIELD;
    case OP_ZERO_WIDE: return OP_ZERO;
    case OP_RETURN_WIDE: return OP_RETURN;
    case OP_GETUPVAL_WIDE: return OP_GETUPVAL;
    case OP_NEWARRAY_WIDE: return OP_NEWARRAY;
    case OP_SETGLOBAL_TAGGED_WIDE: return OP_SETGLOBAL_TAGGED;
    case OP_TEST_WIDE_SKIP: return OP_TEST;
    default: return op;
    }
}
/* Structural validation: instruction boundaries, wide payloads and branches.
   Not a full verifier of arbitrary bytecode memory accesses. */
static inline bool bytecode_boundary(const Instruction *code, size_t words, size_t target) {
    for (size_t pc = 0; pc <= words;) {
        if (pc == target) return true;
        if (pc == words) break;
        pc += opcode_words(OP_GET(code[pc]));
    }
    return false;
}
bool bytecode_validate(const Instruction *code, size_t words);
#endif // OBY_OPCODE_H

#ifndef OBY_FUNCTION_H
#define OBY_FUNCTION_H

#include <stddef.h>
#include <stdint.h>
#include "core/object.h"
#include "core/string.h"
#include "bytecode/opcode.h"
#include "core/drop.h"
#include "interface/native.h"
#include "interface/concurrency.h"

typedef struct {
    size_t offset;
    size_t flag; /* SIZE_MAX: unconditional while its instruction range is live */
    size_t begin;
    size_t end;
    uint32_t type;
    bool parameter;
} CleanupEntry;

typedef struct Function Function;
typedef struct BytecodeStorage BytecodeStorage;

typedef struct {
    uint32_t offset, size, transfer, loans, drop;
    bool moves;
    uint32_t scoped_loans, borrow_size, borrow_transfer, borrow_drop;
    bool borrow_indirect;
} FunctionParameter;

/* Protected borrows, inline captures, and an independent result. The
   caller still checks the concrete borrow layout and live storage ownership. */
bool function_scoped_borrow_valid(const Function *function);
bool function_scoped_borrows_valid(const Function *function, size_t count);
typedef struct { uint32_t transfer, drop; bool moves; } FunctionCapture;
typedef struct { size_t offset; Function *function; } FunctionDependency;
/* Artifact-owned compiler facts. These describe behavior and layouts, never a
   live value's ownership or a native implementation's lifetime contract. */
typedef struct {
    bool checked, calls_native;
    uint32_t effects, body_effects, capture_effects, result_transfer;
    uint32_t scoped_borrows; /* loan effects for all managed/reference inputs together */
    FunctionParameter *parameters;
    FunctionCapture *captures;
    FunctionDependency *globals;
    size_t global_count;
} FunctionConcurrency;

/*
 * A constant in a function's pool. `kind` says which payload member is live;
 * the compiler's `OP_LOADK` unboxes a number into the target slot's kind and
 * writes a String's or Function's pointer as it is.
 */
typedef enum {
    CONST_INT,
    CONST_FLOAT,
    CONST_STRING,
    CONST_FUNC,
} ConstKind;

typedef struct {
    uint8_t kind;
    union {
        int64_t   i;
        double    f;
        String   *str;
        Function *fn;
    } as;
} Const;

static inline Const const_int(int64_t i)      { Const c; c.kind = CONST_INT;    c.as.i = i; return c; }
static inline Const const_float(double f)     { Const c; c.kind = CONST_FLOAT;  c.as.f = f; return c; }
static inline Const const_string(String *s)   { Const c; c.kind = CONST_STRING; c.as.str = s; return c; }
static inline Const const_func(Function *fn)  { Const c; c.kind = CONST_FUNC;   c.as.fn = fn; return c; }

/* A compiled function: an instruction stream plus a constant pool. It is a
   heap value like any other (program-owned, so `object::free` ignores it). */
struct Function {
    Obj          base;
    const char  *name;       /* for debugging */
    Instruction *code;
    size_t       code_len;
    size_t       code_cap;
    Const       *consts;
    size_t       const_count;
    size_t       const_cap;
    int          param_count;
    size_t       parameter_bytes;
    size_t       result_bytes;
    uint32_t     result_drop; /* DROP_NONE for inline/borrowed results */
    bool         align_frame;
    size_t       frame_size; /* bytes of stack the frame needs */
    /* Captured state, when this function is a closure body. */
    size_t       up_count;   /* number of captured values */
    size_t      *up_off;     /* byte offset of each captured value */
    size_t      *up_size;    /* byte size of each captured value */
    size_t       up_total;   /* total bytes: the size of a closure's captures */
    NativeImports *imports; /* artifact-owned native declarations */
    DropSchema  *schema;     /* program-owned, independently retainable by hosts */
    uint32_t     capture_drop;
    CleanupEntry *cleanups;
    size_t       cleanup_count;
    BytecodeStorage *storage; /* borrowed immutable artifact owner, if managed */
    FunctionConcurrency concurrency;
};

/* A fresh function: the header, then `function_init`. */
Function *function_new(const char *name);
void function_init(Function *f, const char *name);
void function_free(Function *f);
bool function_concurrency_valid(const Function *f, size_t global_size);
void function_emit(Function *f, Instruction ins);
int  function_add_const(Function *f, Const c);

#endif // OBY_FUNCTION_H

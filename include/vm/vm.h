#ifndef OBY_VM_H
#define OBY_VM_H

#include <stdbool.h>
#include <stddef.h>
#include "core/arena.h"
#include "core/closure.h"
#include "vm/function.h"

#define VM_FRAMES_MAX 256
#define VM_STACK_INIT 4096   /* bytes */

/* The execution state of one executing function. Registers live at byte
   offsets from `base` into the VM's byte-addressed stack. */
typedef struct {
    Function *fn;
    Closure  *closure;   /* captured state, when executing a closure; else NULL */
    uint32_t  ip;
    size_t    base;      /* byte offset of R[0] */
    size_t    ret_base;  /* caller's byte offset for results */
    size_t    pool_base; /* frame pool height at entry: the frame's region */
    ArenaMark arena_mark;/* frame arena position at entry: the frame's region */
    int       ret_own;   /* how the caller's result slot is owned (OwnKind) */
} Frame;

/* The frame pool: one stack of frame-owned heap values, with a per-frame
   watermark. A value is appended when it is created into a temporary slot
   (kind `POOL_TEMP`) or into a local's own register (`POOL_LOCAL`); a durable
   store marks it promoted (`OBJ_F_PROMOTED`), and a collect frees every entry
   above the frame's watermark that no store promoted. A loop head keeps the
   local entries (a local outlives the loop); a return frees them. */
typedef enum {
    POOL_TEMP = 0,   /* a temporary: reclaimed at a loop head or a return */
    POOL_LOCAL = 1,  /* a local's value: reclaimed at a return, or by a store */
} PoolKind;

typedef struct {
    Obj     *obj;
    uint8_t  kind;   /* PoolKind */
} PoolEntry;

typedef struct {
    PoolEntry *entries;
    size_t     count;
    size_t     cap;
} ObjPool;

typedef struct {
    uint8_t *globals;     /* byte-addressed */
    size_t   global_size; /* bytes */
    uint8_t *stack;       /* byte-addressed */
    size_t   stack_cap;   /* bytes */
    Frame    frames[VM_FRAMES_MAX];
    int      frame_count;
    ObjPool  pool;
    Arena    arena;       /* frame-scoped values: reset at the collect points */
} VM;

void vm_init(VM *vm, size_t global_size);
void vm_free(VM *vm);

/* Execute the top-level program (a compiled `Function`). Returns 0 on success,
   non-zero on a VM error. */
int vm_run(VM *vm, Function *program);

#endif // OBY_VM_H

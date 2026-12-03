#ifndef OBY_NATIVE_H
#define OBY_NATIVE_H

#include <stdint.h>
#include <stdbool.h>
#include "interface/native.h"

/*
 * Native (C) functions callable from OBY through `extern`.
 *
 * `args` points at a block laid out the way a C struct would be — each argument
 * at its natural alignment, in declaration order — and the native writes its
 * result through `result`. The compiler lays the block out from the `extern`
 * signature, which is also what `native_add` registers, so the two cannot
 * drift.
 *
 * `result` is the same address as `args` in the VM, so a native must read every
 * argument it needs before writing its result.
 *
 * A tagged argument (String, Array, `{}`, function, closure) is a pointer to
 * its `Obj`; `null` is NULL. A packed argument is its raw bytes.
 */


/* Registry lifecycle. The other functions call this lazily, so an explicit
   call is only needed to control when the table is first allocated. */
void native_init(void);

/* Register `fn` under `name` (the C symbol written after `extern`), with its
   signature in the compiler's own rendering (`(int, byte[], int) -> int`).
   The compiler checks every `extern` declaration against it, so the two cannot
   drift, and artifacts carry their own referenced declaration table. Returns false if the name is
   already registered. */
bool native_add(const char *name, NativeFn fn, const char *sig);
/* Audited native that never retains, frees, or returns an alias of an argument. */
bool native_add_borrowing(const char *name, NativeFn fn, const char *sig, bool returns_owned);
bool native_borrows_arguments(int id);
bool native_returns_owned(int id);

/* Look up a native by name. Returns its id, or -1 if not found. */
int native_find(const char *name);

/* The name registered for `id`, or NULL if `id` is out of range. */
const char *native_name(int id);

/* The signature registered for `id`, or NULL (out of range, or a native the
   compiler emits itself and no `extern` declares). */
const char *native_sig(int id);

/* Invoke the native with `id`: `slots` is the argument block and `result` the
   result slot (the same address, in the VM). Does nothing for an invalid id. */
void native_call(int id, void *slots, void *result);
void native_error(const char *message);
const char *native_last_error(void);

/* Register the built-in natives the prelude depends on. Idempotent. */
void native_register_std(void);

/* Explicit application wiring for compiler declarations and VM implementations. */
NativeCatalog native_catalog(void);
const NativeHost *native_host(void);

#endif // OBY_NATIVE_H

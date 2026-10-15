# The `extern` Keyword in OBY

`extern` declares a function whose implementation is **native** — written in C
rather than OBY. It is how a script reaches the outside world (files,
terminals, allocation, and so on).

## Syntax

```
extern NAME(param, ...) [-> type]
```

- `NAME` is the **C symbol**: the key the function is registered under in the
  native registry.
- The parameter list and optional return type describe the OBY-facing
  signature. Omitting `-> type` means the function returns `void`.
- `extern` may appear in three positions:

| Position | Example | Binds |
|----------|---------|-------|
| top level | `extern native_add(int a, int b) -> int` | the name `native_add` |
| assignment | `write = extern write(int fd, byte[] buf, uint count) -> int` | the name `write` |
| member | `std::write = extern write(int fd, byte[] buf, uint count) -> int` | `std::write` |

The OBY name (left of `=`) and the C symbol (after `extern`) are independent,
so one native can back several names:

```
int::to_str = extern int_to_str(int n) -> String
int_to_text = extern int_to_str(int n) -> String
```

## Resolution

`extern` names are resolved **at compile time** against the native registry. If
the C symbol is not registered, compilation fails:

```
script.oby:1:1: error: unknown native 'no_such_native'
```

A typo is therefore caught before the program ever runs.

## Writing a native in C

Every native has a uniform signature — it receives a pointer to its argument
block and writes its result through `result`:

```c
typedef void (*NativeFn)(void *args, void *result);
```

The block is laid out the way a C struct would be: each argument at its natural
alignment, in declaration order. The compiler lays it out from the `extern`
signature, which is also what `native_add` registers, so the two cannot drift.
`result` is the same address as `args` in the VM, so read every argument you
need before writing the result. A native casts `args` to its own struct:

```c
typedef struct { int32_t fd; Array *buf; int32_t count; } write_args;

static void nat_write(void *args, void *result) {
    write_args *a = args;
    ssize_t n = write(a->fd, a->buf ? a->buf->buffer : NULL, (size_t)a->count);
    *(int32_t *)result = (int32_t)n;
}
```

A **tagged** argument (`String`, `Array`, `{}`, function, closure) is a pointer
to its `Obj`; `null` is `NULL`. A **packed** argument (`int`, `byte`, `float`,
a user packed type) is its raw bytes, so nothing is boxed and a packed aggregate
can cross the boundary as it is. A tagged result is a pointer (`String *`,
`Array *`, `Obj *`), a packed one its raw value.

Implementations live in a domain file under `src/native/` (for example
`src/native/io.c`) and expose a registration hook:

```c
/* src/native/io.c */
#include <unistd.h>
#include "native/io.h"
#include "native/native.h"

void io_register_natives(void) {
    native_add("write", nat_write, "(int, byte[], int) -> int");
}
```

The signature string is the compiler's own rendering of the `extern`
declaration, and `check_native_signature` compares every declaration against
it, so a native and its declaration cannot drift.

Register the domain once, from `native_register_std()` in
`src/native/native.c`:

```c
void native_register_std(void) {
    native_init();
    io_register_natives();
}
```

Then add the source file to `.sources` and declare the function in the prelude
so scripts can see it:

```
write = extern write(int fd, byte[] buf, uint count) -> int
```

## Example

With the native registered and declared, a script calls it like any other
function:

```
write(1, "hello\n", 6)
```

- `1` is stdout.
- `"hello\n"` arrives as a `String *`.
- `6` is the byte count.

The call resolves to the registered `"write"` native, which calls POSIX
`write()`.

## Notes

- `native_add` rejects duplicate names, so registration is idempotent.
- `native_register_std()` runs from `sema_init`, so natives are always present
  before any `extern` is resolved.
- Heap values (`String`, `Array`, `{}`) are freed manually — there is no GC.
  The kind in each value's `Obj` header says which it is.

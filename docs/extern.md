# The `extern` Keyword in OBY

For Oby 0.9 cleanup and `ref<T>` storage semantics, see [memory](memory.md).

`extern` declares a function whose implementation is **native** — written in C
rather than OBY. It is how a script reaches the outside world (files,
terminals, allocation, and so on).

## Direct C library declarations

```oby
Example := extern "C" "lib/libexample.so" {
    example_length(ref<byte> text) -> int
    example_close()
}
```

This top-level block names a shared library relative to the declaring file.
Functions use their actual C signatures and are called as
`Example::example_length(...)`. Structs declared inside the block are named
`Example::Point`, for example. The namespace is resolved at compile time; the C
symbol names and calling convention stay unchanged. Omitting the namespace name
keeps the existing global declarations. No native registry entry, application
project JSON or package JSON is required. Ordinary
Oby structs supply C layouts, and ordinary aliases can rename functions.
`String.to_cstr()` explicitly borrows a C string pointer;
`String::from_cstr()` explicitly copies one back into Oby storage.

Checking and source emission do not load native code. The execution host handles
library loading, symbol resolution and libffi calls. See
[C libraries](native-packages.md) for generation, supported types and deployment.

The catalog-based syntax below remains available for host-provided primitives
and legacy packages. Its uniform native call interface is distinct from a
function's actual C ABI.

## Syntax

```
extern NAME(param, ...) [-> type]
```

- `NAME` is the **C symbol**: the key the function is registered under in the
  supplied declaration catalog (the standard host populates it from its registry).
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
int::to_str := extern int_to_str(int n) -> String
int_to_text := extern int_to_str(int n) -> String
```

## Resolution

`extern` names are resolved **at compile time** against the supplied native declaration catalog. If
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
a user struct type) is its raw bytes, so nothing is boxed and a struct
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

The application can register the domain once, from `native_register_std()` in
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
write := extern write(int fd, byte[] buf, uint count) -> int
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
- The CLI supplies standard declarations before frontend checking and supplies
  standard implementations separately when starting the VM.
- Heap results receive generated caller cleanup; ordinary arguments reference
  existing storage. A `move` native parameter takes responsibility for cleanup.
  Manual host values require an explicit typed destructor/schema contract.
  Raw `ob_free` releases the allocation/buffer, not typed children.

## Compiler/runtime boundary

The standard host exposes declaration metadata via `native_catalog()` and runtime
implementations via `native_host()`. Applications wire them into `Frontend` and
`VM` explicitly. The language checker never registers or calls native code.
Artifacts contain owned, local native import declarations; the runner binds them
by name/signature/flags and any declared structural ABI fingerprint at execution time. See [backends](backends.md).

## Mixed inline structs

`Item := struct { byte tag; int id; double weight }` lays out fields in
source order with natural alignment and trailing padding. Nested packed types
are inline too. These types cross the existing native adapter boundary as raw
value bytes, with no object header. Both the enclosing argument block and each
mixed value include their C struct tail padding. Adapters should copy argument
bytes into a properly aligned local C struct with `memcpy` before accessing it;
VM register addresses need not satisfy the C type's alignment. Read arguments
before writing the overlapping result area. Equality ignores padding bytes.

This representation does not itself call arbitrary C symbols. A native adapter
still implements the uniform `void (*)(void *, void *)` contract. Generating
those adapters from headers and loading/linking third-party libraries remain
the next binding steps.

## Third-party adapters

The [native package SDK](native-sdk.md) supplies a versioned adapter/host-service
boundary with explicit per-instance state. Package extern declarations are
checked structurally as well as by signature text. The standard CLI does not
yet discover these packages automatically; the SDK fixture uses an embedding
host, while CLI loading and header generation remain next.

Third-party adapters can be distributed as [native packages](native-packages.md).
The project manifest provides extern metadata to both the CLI and LSP.

Ordinary C symbols can use the libffi backend, with generated declarations and
layout metadata; no adapter code is required. See [native packages](native-packages.md).

# C function pointers and callbacks

`cfunc<Fn>` is a raw C function pointer with the exact signature `Fn`.
It is distinct from an Oby function/closure and is not an owning heap value.
Functions imported with `extern "C"` can accept and return these pointers;
inline C structs may contain them. A non-null pointer can be called normally.
Calling a null pointer produces a runtime error.

`Callback<Fn>` owns a libffi bridge from C into a named Oby function or closure:

```oby
type NumberFn = (int) -> int
double_number := (int value) -> int { return value * 2 }

run := () {
    callback := Callback<NumberFn>(double_number)
    cfunc<NumberFn> pointer = callback.pointer()
    assert(pointer(21) == 42)
    assert(callback.error() == "")
}
run()
```

A normal direct call such as `Raylib::GetScreenWidth()` already has a C signature
from its declaration and does not require a separate function-pointer variable.

The callback signature must use supported C types. Ordinary Oby functions,
Strings and managed arrays cannot be substituted for C values. C scalars,
naturally laid out structs, and explicit data/function pointers retain their C
ABI. Narrow signed and bool values are normalized on both sides of the bridge.
C prototypes, nested pointer signatures and ABI hashes survive saved images and
relocated bundles; no live pointer or executable bridge is serialized.

## Ownership and C registration

Keep the Callback owner alive for the entire time C may use its pointer.
Copying a cfunc value does not retain that owner. Registration/removal use the
actual upstream C API; Callback does not automatically know which C library has
retained a pointer. Unregister it and synchronize with completed C calls before
releasing its owner. This raw C lifetime obligation is explicit.

A closure must be passed with its ordinary ownership transfer, for example
`Callback<NumberFn>(move operation)`. The compiler reuses the ownership graph
proof to reject borrowed captures and live aliases of moved captured storage.
Known named functions and locally proven closures are supported; an opaque
callable parameter may require further ownership summaries before it can be
retained. This does not impose worker-body restrictions on synchronous callbacks.

Destroying a callback from inside its invocation is an error. Observed C calls
defer cleanup until the outer C call returns, including nested calls. An embedding
host invoking the pointer directly must keep the source VM alive through the C
call; deferred cleanup at VM close handles that host boundary. The source VM and
its native host must outlive all callback invocations.

## Execution and errors

Calls on the creating thread reenter the source VM with independent activation
and runtime scratch/error storage. Calls on C-owned threads use a separately
prepared VM with immutable function dependencies, checked body/capture metadata,
and scoped C argument borrows. They do not execute program entry or enter a main
VM that is running on another thread. Mutable main globals, unreviewed native
calls, and unproven pointer retention are rejected for foreign-thread entry;
these restrictions do not prevent same-thread use of that callback.

A callback supports same-thread reentrancy. Overlapping execution of one Callback
on different threads is rejected; separate owners have separate execution contexts.
The isolated stack is reserved when the owner is constructed. This alone is not
a hard real-time guarantee: raylib audio effect/lifetime validation remains a
separate acceptance gate.

A failing callback returns an ABI-safe zero to C. A synchronous failure fails the
surrounding Oby C call after C returns, with the callback trace included. The
first failure is also retained in the owner. `error()` and `trace()` return owned
String copies and initially return empty strings; polling is synchronized with
foreign-thread calls. Successful later calls do not clear a recorded failure.

The hardware-independent raylib fixture in `tests/c_callback_ffi_test.py` registers,
invokes and removes a real SaveFileText callback. Logging uses the scoped [CVaList](c-va-list.md) borrow. Direct [C variadic calls](c-varargs.md) use promoted per-call signatures;
va_list storage is not generated as an ordinary record pointer.

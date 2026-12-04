# Borrowed C formatting arguments

`CVaList` represents a C va_list borrowed for the duration of a callback.
`CVarArgs::format(format, args)` reads a copy and returns an owned String:

```oby
type LogFn = (int, ref<byte>, CVaList) -> void
log_message := (int level, ref<byte> format, CVaList args) {
    message := CVarArgs::format(format, args)
    print(message)
}
```

A format such as `Loaded %i textures` and its C argument 5 produce the String
`Loaded 5 textures`. The format parameter is a C string pointer, matching C
logging callbacks. This uses C printf formatting, not Oby interpolation.
Embedded NUL output bytes are preserved using the explicit formatted length.
The returned String can be kept after the callback returns.

Formatting uses va_copy/va_end for both sizing and writing; the original list
is not consumed. Repeated formatting and normal C consumption after the callback
therefore still see the original arguments. Invalid format/type combinations
remain subject to C's formatting contract; an opaque list has no runtime type
information with which to validate an arbitrary format string.

The initial implementation supports Linux x86-64 System V. It respects register
and stack argument areas rather than interpreting va_list as a universal pointer
or copying its bytes. The target's va_list size/alignment participates in ABI
fingerprints. Unsupported targets reject CVaList interoperability.

## Borrow scope

A CVaList can be received as a parameter and copied into local aliases. It may
be forwarded to helpers whose parameter summaries prove call-duration use.
Direct C declarations with the existing borrowing contract may consume it during
the call, for example a vprintf-family function. Such C code must honor that
contract. The formatting helper always consumes a copy instead.

The compiler rejects returning, capturing or storing a CVaList in fields/arrays,
taking references to it, manufacturing one, or transferring it to a worker.
An indirect helper without a scoped parameter proof is rejected. Formatting also
checks that the borrow is active on the current callback thread before accessing
C storage. The marshaller restores outer borrow scopes after nested entry/failure.

C arrays in function parameters are adjusted to their canonical pointer types.
In particular, the System V va_list parameter is a pointer to its one-element
array's record, while an inline va_list field is not a supported value-copy layout.

## Callback errors and raylib

Formatting failures follow the ordinary callback error path: synchronous calls
fail the surrounding Oby C call after C returns, while foreign-thread callers
receive a safe zero result and Callback.error()/trace() retain the failure.
The formatter is usable in checked foreign-thread callback contexts, but it
allocates an owned String and is not an allocation-free audio operation.

The raylib oracle registers a real TraceLog callback, formats integer, floating
and string arguments, and removes the callback. It also checks formatting from
a C-owned thread. Direct Oby calls to TraceLog/TextFormat still need C variadic
call support; CVaList handles the receiving side of the C boundary.

Bytecode format 38 adds the formatting instruction and CVaList ABI descriptor.
No live va_list, callback token or C pointer is serialized.

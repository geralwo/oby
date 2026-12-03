# Unsigned 16-bit integers

`uint16` stores an unsigned value from 0 through 65535 in two bytes. On the
Linux x86-64 target its size, alignment and C ABI match `unsigned short`.
Bindgen uses it for scalar values, pointers and struct fields, including
raylib's `Mesh.indices`.

```oby
uint16 index = 65535
int wider = index             // implicit, every uint16 fits
uint16 wrapped = uint16(-1)   // explicit narrowing: low 16 bits, 65535
uint16[] indices = [0, 32768, 65535]
```

Integer literals are checked against the destination range. A negative literal
or 65536 cannot initialize a uint16 directly. Integer values narrow explicitly
with `uint16(value)`, keeping their low 16 bits; `uint16()` initializes zero.
As with existing unsigned constructors, convert a floating value to an integer
first if needed. No new float-to-integer conversion policy is introduced.

Conversions that preserve every value widen implicitly: byte to uint16, uint16
to int/uint/int64/uint64, and to float/double. Bool conversions follow the native
[bool rules](bool.md). Widening values does not reinterpret arrays or function
signatures with different storage widths.

Arithmetic between two uint16 values wraps modulo 65536. Mixed operands follow
the existing integer promotion rules; for example, adding an int to uint16
produces an int. Bitwise operations and shifts preserve the applicable operand
width. Shift counts must be between 0 and 15 for a uint16 left operand; invalid
constant counts are rejected and invalid dynamic counts raise a runtime error.
Division/modulo by zero raise a runtime error. Convert to a signed type before
negating an unsigned value.

Typed arrays, packed fields, references, generic storage, captures and Thread
inputs/results preserve the two-byte representation. String interpolation uses
the unsigned numeric value.

See [the runnable example](../tests/uint16_test.oby) and
[C ABI and Mesh probe](../tests/uint16_ffi_test.py).

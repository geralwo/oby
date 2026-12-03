# Native bool

`bool` is a distinct built-in type with the values `false` and `true`. It uses
one byte, normalized to 0 or 1. On Linux x86-64 it matches C `_Bool` in size,
alignment, function parameters/results and struct fields. Generated C bindings
use this same type.

```oby
bool enabled = true
ready := 3 > 2              // bool
bool requested = 256        // true
bool fraction = 0.25        // true
int count = true            // 1

if 1 { print("still valid\n") }
```

Comparisons and `and`, `or`, `not` produce `bool`. Logical operators still
short-circuit. Numeric conditions keep their existing truthiness: zero is false
and nonzero is true. Conditions do not require a boolean value.

Numeric values convert implicitly to bool using zero/nonzero, including floats;
this test happens before integer truncation. Bool converts to numeric 0/1.
`bool(value)` and numeric constructors provide explicit conversions too.
Arithmetic on booleans promotes to an integer; `true + true` is the int 2.
Mixed operations use the other numeric operand's domain, with byte-width
arithmetic promoted to int. Existing non-boolean numeric conversion rules remain
unchanged. String interpolation retains numeric 0/1 formatting for bool.

These are value conversions. They do not reinterpret a `bool[]` as an `int[]`,
or change the layout of a function value's parameters/results. Such storage and
function types must match. Typed bool arrays, fields, generic values, captures
and Thread inputs/results keep their one-byte representation.

Object comparison operators may return bool or the existing int. Their comparison
expressions produce a normalized bool in either case. Existing C bindings that
spell one-byte boolean returns as byte continue to work; newly generated
bindings use bool for parameters, fields and results.

See [the runnable language example](../tests/bool_test.oby) and
[C ABI integration checks](../tests/bool_ffi_test.py).

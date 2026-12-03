# Signed bytes

`int8` is a signed one-byte integer with range -128 through 127 and alignment 1.
It follows the existing integer conversion rules: preserving widening is implicit,
while narrowing and conversions to unsigned types require explicit construction.
For example, `int value = int8(-128)` preserves the sign, and `int8(255)` is -1.
`int8()` is zero. Direct floating-point construction is rejected; convert through
an existing integer type first. Bool conversions use the shared numeric rules.

Arithmetic between int8 values retains the one-byte result and wraps to the low
eight bits. Right shift is arithmetic, comparisons use signed values, and shift
counts must be between zero and seven. Division by zero remains a runtime error.
The minimum value divided by -1 wraps to -128, as does negating -128.

The type works in fields, arrays, references, generics, and Thread arguments and
results. Its C ABI is signed char, distinct from unsigned `byte`. Bindgen maps
signed scalar C char to int8 and explicit signed-char pointers to ref<int8>.
Plain char pointers and inline char arrays remain byte storage for text/buffers.
Character literals retain their byte type, so a signed C delimiter is explicit:
`TextSplit(text.to_cstr(), int8(','), count)`.

Bytecode image format 36 adds the int8 value kind. Older runners reject these
images rather than interpreting signed bytes as unsigned storage.

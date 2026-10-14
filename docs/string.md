# String Primitive in OBY

The `String` type in OBY is designed as a core primitive for the virtual machine. Unlike standard C strings (`char*`), OBY strings are structured to be efficient for VM operations like dictionary lookups, concatenation, and interpolation.

## Structure

The `String` struct is defined in `include/core/string.h`:

```c
typedef struct {
    size_t length;
    size_t hash;
    Array  view;   /* the `s.buffer` byte[] view, aliasing the bytes */
} String;
```

The bytes follow the struct **in the same allocation** (NUL-terminated, reached
with `string_data(s)`), so a string is one `malloc`/`free` pair — the struct,
the bytes and the view together.

### Fields
- **`length`**: Stores the exact length of the string. This allows OBY to support strings containing null bytes (`\0`) and provides $O(1)$ access to string length.
- **`hash`**: A precomputed hash value (DJB2). This is critical for performance, as it allows the VM to compare strings or perform hash table lookups in $O(1)$ time after the initial hash check. `string_concat` continues the left operand's hash over the right one, so a concatenation is hashed exactly once.
- **`view`**: The embedded `byte[]` handed out for `s.buffer`. Its `buffer` points at the string's bytes and `flags` is 0, so it never owns them (`object::free` on it is a no-op) and cannot grow (that is a runtime error). It is materialized with the string, so touching `s.buffer` allocates nothing. A String's own flag lives in this word, `STRING_F_CONST`: an image constant is program-owned, so `object::free` ignores it, like a number.

## Design Philosophy

1.  **Immutability**: OBY strings are treated as immutable. Once created, they are not modified — the cached hash and hash-table keys depend on it. A write through a view (`s.buffer[i] = x`) is therefore a runtime error, not a silent change of the bytes.
2.  **Performance**: By storing the length and hash, we avoid repeated `strlen()` or re-hashing calls during VM execution, and one allocation keeps a string's bytes next to its header.
3.  **Ownership**: The `String` owns its bytes and its view; one `free` releases everything. A script frees what it builds with `object::free`; a string in a function's constant pool (a literal) is program-owned and ignored by `object::free`.

## Usage

### Lifecycle
- **Creation**: Use `string_new()` for standard strings or `string_new_len()` if you have a specific length (useful for parsing).
- **Destruction**: `string_free()` releases the whole block. A string a script does not free leaks (there is no GC).

### Interpolation
The compiler expands `${expr}` at codegen time into a byte builder — there is
no runtime helper and no intermediate string: `OP_NEWARRAY` makes the buffer,
one `str_buf_add_*` call per part appends the formatted bytes (`str_buf_add_str`
for a String part; `str_buf_add_int`/`_uint32`/`_uint64`/`_float` for packed
parts, matching `to_str`'s `%lld`/`PRIu32`/`PRIu64`/`%g`; `str_buf_add_any` for
other tagged values), and `str_buf_build` copies the bytes into the result
String and frees the builder.

## Future Considerations
- **Interning**: To save memory and speed up comparisons, OBY may implement a pool where identical string literals are shared. Literals are already marked (`STRING_F_CONST`), which is what such a pool needs to make script `object::free` calls safe.
- **GC Integration**: Strings are a built-in primitive (`VAL_STRING`), not an `Obj`. If a GC is added, it will need to track them separately.

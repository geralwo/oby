# String Primitive in OBY

For Oby 0.8 cleanup and `ref<T>` storage semantics, see [memory](memory.md).

The `String` type in OBY is designed as a core primitive for the virtual machine. Unlike standard C strings (`char*`), OBY strings are structured to be efficient for VM operations like dictionary lookups, concatenation, and interpolation.

## Structure

The `String` struct is defined in `include/core/string.h`:

```c
typedef struct {
    Obj    base;   /* kind = OBJ_STRING */
    size_t length;
    size_t hash;
    Array  view;   /* the `s.buffer` byte[] view, aliasing the bytes */
} String;
```

The bytes follow the struct **in the same allocation** (NUL-terminated, reached
with `string_data(s)`), so a string is one `malloc`/`free` pair — the header,
the struct, the bytes and the view together.

### Fields
- **`base`**: The shared heap header (`core/object.h`): `kind` is `OBJ_STRING`, and `flags` carries `OBJ_F_CONST` for an image constant (program-owned, so `free` ignores it, like a number).
- **`length`**: Stores the exact length of the string. This allows OBY to support strings containing null bytes (`\0`) and provides $O(1)$ access to string length.
- **`hash`**: A precomputed hash value (DJB2). This is critical for performance, as it allows the VM to compare strings or perform hash table lookups in $O(1)$ time after the initial hash check. `string_concat` continues the left operand's hash over the right one, so a concatenation is hashed exactly once.
- **`view`**: The embedded `byte[]` handed out for `s.buffer`. Its `buffer` points at the string's bytes and it is marked `OBJ_F_READONLY`, so it never owns them (`free` on it is a no-op) and cannot grow (that is a runtime error). It is materialized with the string, so touching `s.buffer` allocates nothing. A stored view remains a reference: keep its source string alive; no promotion or lifetime extension occurs.

## C string pointers

`text.to_cstr()` returns a borrowed `ref<byte>` into the existing NUL-terminated
bytes. It does not allocate or copy. It rejects null Strings and embedded NUL
bytes. Keep the backing String alive while C uses the pointer. The pointer must
not be written to or freed; `ref<byte>` does not encode C constness.

`String::from_cstr(pointer)` copies a valid NUL-terminated C string into an owning
Oby String. Null pointers produce an error. Release any foreign allocation using
its own library's release function after copying. See [C bindings](native-packages.md).

## Design Philosophy

1.  **Immutability**: OBY strings are treated as immutable. Once created, they are not modified — the cached hash and hash-table keys depend on it. A write through a view (`s.buffer[i] = x`) is therefore a runtime error, not a silent change of the bytes.
2.  **Performance**: By storing the length and hash, we avoid repeated `strlen()` or re-hashing calls during VM execution, and one allocation keeps a string's bytes next to its header.
3.  **Ownership**: The `String` owns its bytes and its view; one `free` releases everything. Generated cleanup releases ordinary owning bindings; `free` explicitly releases manual allocations. A string in a function's constant pool (a literal) is program-owned and ignored by `free`.

## Usage

### Byte indexing

`s[i]` returns a `byte`, so `"hello"[1] == 'e'`. It is defined in the
prelude as `String.[] := (int i) -> byte { return self.buffer[i] }`.
The index is a zero-based byte offset, consistent with `length` and `slice`;
it does not decode UTF-8 characters. Negative indices and indices at or past
`s.length` are runtime errors. A lexer checks `i < s.length` before reading.
Strings are immutable: `s[i] = value` and compound indexed assignments are
compile errors. The existing read-only `s.buffer` view remains available.

### Lifecycle
- **Creation**: Use `string_new()` for standard strings or `string_new_len()` if you have a specific length (useful for parsing).
- **Destruction**: `string_free()` releases the whole block. A string a script does not free leaks (there is no GC).

### Interpolation
The compiler expands `${expr}` at codegen time into a byte builder — there is
no runtime helper and no intermediate string: `str_buf_scratch` hands out the
shared builder (a nested interpolation gets a fresh array instead), one
`str_buf_add_*` call per part appends the formatted bytes (`str_buf_add_str`
for a String part; `str_buf_add_int`/`_uint32`/`_uint64`/`_float` for packed
parts, matching `to_str`'s `%lld`/`PRIu32`/`PRIu64`/`%g`; `str_buf_add_any` for
other tagged values), and `str_buf_build` copies the bytes into the result
String and empties the builder.

## Future Considerations
- **Interning**: To save memory and speed up comparisons, OBY may implement a pool where identical string literals are shared. Literals are already marked (`OBJ_F_CONST`), which is what such a pool needs to make script `free` calls safe.
- **GC Integration**: A String is a heap value like any other (an `Obj` header, kind `OBJ_STRING`), so a GC would find it through the same header.

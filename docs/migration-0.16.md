# Oby 0.16: self-contained C bindings

Importing a binding source file now supplies its library declarations:

```oby
extern "C" "lib/libexample.so" {
    example_length(ref<byte> text) -> int
}
```

The path resolves relative to that source file. Functions enter the importing
program's normal scope; ordinary Oby assignments can alias them. Declarations
use actual C scalar, struct and pointer types. Struct layouts and signatures
come from the checked Oby source. Library loading and libffi remain host duties;
the frontend and VM remain independently buildable.

Neither `oby.project.json` nor `package.json` is required. Header generation now
defaults to this form, emitting `bindings.oby` and copying the shared library.
`--id` and `--version` are optional for this workflow. Older JSON packages and SDK
adapters remain supported; `--legacy-manifest` explicitly selects the generator's
old output and String/buffer conversion hints.

`String.to_cstr()` returns a borrowed `ref<byte>` into its existing NUL-terminated
storage. It allocates nothing and rejects null Strings and embedded NUL bytes.
The pointer is read-only by contract: do not write through it, free it, or let C
retain it beyond the backing String's lifetime. Raw references do not retain
their owners. `String::from_cstr(pointer)` copies a valid NUL-terminated C string
into independently owned Oby storage and rejects null pointers. Release foreign
allocations explicitly using the library's release function after copying.

Named extern blocks provide compile-time namespaces:

```oby
Raylib := extern "C" "lib/libraylib.so" {
    Vector2 := struct { float x; float y }
    InitWindow(int width, int height, ref<byte> title)
    GetMousePosition() -> Vector2
}
```

Call `Raylib::InitWindow(...)` and use `Raylib::Vector2` for the generated struct.
C symbols retain their original names. `tools/bindgen.py --namespace Raylib`
generates this form; the Raylib example now uses it. Unnamed blocks and global
bindings remain supported. Namespaces cannot be instantiated or used as value
types. No new VM instructions or image-format changes are required. Frontend
embedding clients should rebuild for the updated AST/Type headers.

`ref<T>(value)` now supports explicitly typed reference construction. It takes
an exact target's address, copies a matching reference or accepts null; it does
not convert values, reinterpret memory or allocate storage. `ref value` remains
available. Inferred reference field defaults now preserve their reference type,
and generic type defaults are checked in their declaration context even when
first instantiated inside a function. See [memory](memory.md).

Recompile bytecode and bundles for **image format 22**. Native requirements can
now contain embedded C declaration data. The runner reads that data without
source files or JSON sidecars. Deployment copies the required shared libraries
under the artifact's `native/` directory; distribute that directory alongside
the executable or raw bytecode. The primary executable is still one file, but
external shared libraries remain separate. Legacy packages retain their original
manifest deployment behavior. The native SDK ABI remains version 1.

The development CLI attaches checked source declarations before releasing the
frontend. Embedding tools using source C blocks must perform the corresponding
host wiring; `native_source_attach` is the development tool's example, rather
than a dependency of the standalone frontend, bytecode backend or VM.

The source C subset currently excludes implicit String/array conversions, enums,
C bool parameters/fields, callbacks, varargs, unions and non-natural layouts.
The header generator exposes one-byte C bool results as byte (0/1). These restrictions are
unchanged C interoperability work, not new runtime conversions.

This release also fixes ownership spill relocation walking wide instruction
payloads as though they were instructions. The integration test combines large
C values with owning String temporaries to cover that case.

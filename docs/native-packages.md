# C libraries and native packages

The default C binding workflow needs an Oby binding source and the compiled
shared library. Application code imports the source normally:

```oby
use "vendor/example/bindings.oby"
message := "hello"
length := Example::example_length(message.to_cstr())
```

A minimal `vendor/example/bindings.oby` is:

```oby
Example := extern "C" "lib/libexample.so" {
    example_length(ref<byte> text) -> int
}
```

The library path resolves relative to the binding file, independent of the
working directory. The current portable package form uses relative paths
without empty, `.` or `..` components. A named block introduces a compile-time
namespace: its functions use `Example::example_length`, and structs declared
inside it use names such as `Example::Point`. Neither leaks into global scope.
The actual C symbol name stays `example_length`. Structs and type aliases inside
the block use ordinary Oby declaration syntax. An unnamed block keeps the original
global declaration behavior. Ordinary aliases can rename functions when desired.
Other structs and helper functions are ordinary Oby source. No application project file or package JSON
file is needed. The frontend checks declarations without opening the library;
only execution opens it and resolves referenced symbols, on the VM caller's
thread. Unused native declarations do not require their symbols at runtime.

## Generate a binding

Authors need Python and libclang. Consumers need only Oby, the binding source and
its shared library:

```sh
python3 tools/bindgen.py \
  --header path/to/library.h \
  --library path/to/libexample.so \
  --output vendor/example --namespace Example
```

This produces `bindings.oby` plus `lib/libexample.so`. It emits no C adapter and
no JSON sidecars. Use `--prefix`, repeated `--function` or `--exclude` to select
exports. `--namespace Name` wraps the generated types/functions in one named
extern block; omitting it keeps global declarations. `--target` and
`--clang-arg` configure header parsing. The binary and
header configuration must match the target architecture and C ABI. Generation
neither compiles nor opens the supplied library. The runnable
[example](../examples/native-ffi/README.md) includes a precompiled-library option.

Supported source C types are bool, byte, int8, uint16, signed/unsigned 32/64-bit integers,
float/double, void, typed/opaque data pointers and naturally laid out nonempty
structs, including large and nested structs. Define struct fields with ordinary
Oby syntax; no second layout description is required. Strings, managed arrays,
objects and ordinary Oby functions are not C values. Typed `cfunc<Fn>` values
represent C function pointers; owning `Callback<Fn>` bridges are described in
[C callbacks](c-callbacks.md). Callback va_list parameters use the scoped
[CVaList](c-va-list.md) borrow and CVarArgs::format for owned text. C bool parameters, results and fields
use the native [bool](bool.md) type with canonical 0/1 storage. C enums preserve
the target integral representation and explicit member values. Direct
[C variadics](c-varargs.md) use C default promotions. Unsupported integer widths,
unions, bitfields and packed/explicit alignment remain outside this subset. Fixed C array fields use existing inline packed storage,
including nested arrays, arrays of inline structs and plain char byte storage;
see [inline C arrays](c-inline-arrays.md). Inline arrays of C data/function pointers use the same packed storage and
compile-time indexing. Flexible/variable arrays remain explicitly unsupported. Multiple public typedef names for a reachable
struct are emitted as ordinary Oby type aliases sharing one layout and ABI identity.

## Explicit Strings, buffers and resources

```oby
message := "hello"
ref<byte> pointer = message.to_cstr()
copy := String::from_cstr(pointer)
```

`to_cstr()` borrows the String's existing NUL-terminated storage without copying
or allocating. Embedded NUL bytes and null Strings produce errors. Keep the
String alive while C uses the pointer; C must not write or free it. The raw
`ref<byte>` type does not enforce constness. For APIs retaining a pointer or
writing a buffer, supply suitable explicitly managed storage.

`String::from_cstr()` copies a valid NUL-terminated pointer into a new Oby String.
Null pointers are errors; other pointer validity is the programmer's duty. A C
allocation must still be released by the appropriate C function. For a nonempty
array, `ref bytes[0]` supplies its buffer address; pass the length separately with
the C function's declared integer type. Pass null explicitly for an empty buffer
when the C API permits it. See the example for both directions and cleanup.

## Compile and distribute

```sh
build/oby main.oby
build/oby --compile main.oby dist/app.obc
build/oby --run-bytecode dist/app.obc
build/oby --bundle main.oby dist/app
./dist/app
```

Create `dist` first. Bytecode embeds the native declaration data, and deployment
copies shared libraries under `dist/native/`. Distribute the whole directory;
running the artifact needs no binding source, header, generator or JSON file.
Library dependencies must be available to the system loader; deployment does not
rewrite RUNPATH. Oby statically includes libffi in its tool and embedded runner.
The tested build and bundling workflow is Linux/WSL; a full native Windows port
is separate work. See [0.16 migration](migration-0.16.md).

# Legacy JSON packages and SDK adapters

The default C binding route uses **libffi**, a shared library and data-only
metadata. No generated C file, adapter binary or special descriptor symbol is
needed in the upstream library. Oby links libffi statically into the development
tool and its embedded runner; consumers do not install libffi separately.

The tested executable/build/package workflow currently targets Linux, including
WSL. The symbol-loader shim also has a Windows implementation, and libffi itself
supports Windows; a complete native Windows build and executable bundler remain
separate work. Metadata and libraries must match the exact target architecture,
C ABI and header configuration.

## Use a package

Place `oby.project.json` beside the script or in a parent directory:

```json
{"schema":1,"native_packages":["vendor/fixture/package.json"]}
```

The nearest project file is selected by searching upward from the entry script.
Paths are relative to that project file. `--project path/to/project.json` before
the script overrides discovery, including for `--lsp` and `--run-bytecode`.
Import the declarations normally:

```oby
use "vendor/fixture/bindings.oby"
session := fixture_session_create()
widget := fixture_widget_create(session, 42)
assert(fixture_widget_value(widget) == 42)
fixture_widget_destroy(widget)
fixture_session_destroy(session)
```

Opaque handles are `ref<void>`; typed pointers use `ref<T>`, including nested
references. These are raw references, with explicit resource release. No owner
registry or automatic native destructor is added. C functions retaining pointers
require caller-managed lifetimes. A String/buffer conversion borrows storage for
the duration of the call; use raw references and keep their backing storage alive
when retention is part of the C API.

## Generate from a header and shared library

Authors need Python and `clang.cindex`/libclang (tested with
`python3 -m pip install libclang==18.1.1`). Package consumers need none of those.
The generator parses the header and emits Oby source plus JSON. It neither
compiles C code nor loads the upstream library:

```sh
python3 tools/bindgen.py --legacy-manifest \
  --header path/to/library.h \
  --library path/to/libexample.so \
  --output vendor/example \
  --id example --version 1.0.0
```

Use `--prefix`, repeated `--function` or repeated `--exclude` to select exports.
`--native-prefix` changes native export names to avoid collisions; public aliases
can be configured in hints. By default functions come from the input header;
explicit `--function` selections may also name its included declarations. `--target` sets the Clang target and
manifest target. Repeat `--clang-arg` for defines and include paths, for example
`--clang-arg=-DMY_FEATURE=1` and `--clang-arg=-I/path/to/includes`.

On native Linux, installed GCC resource headers are used if available; other
setups can supply Clang resource/include paths explicitly. A local Python module
installation can be selected with `--clang-python-path`. The binary must have
been compiled with matching header/target/defines. Ordinary C libraries cannot
attest their signatures: symbol lookup does not prove ABI compatibility.

Supported initial types are 32/64-bit signed and unsigned integers, unsigned
bytes, float/double, void, data pointers and natural-layout nonempty structs.
Structs larger than 255 bytes are supported. Struct arguments/results and nested structs are
passed using the target C ABI. Opaque struct pointers are represented as
`ref<void>`; complete struct pointers are typed when their layout is supported.
Recursive pointees are kept opaque by generation. Unsupported signatures fail
with a named diagnostic. This version rejects callbacks, varargs, unions,
bitfields, packed/explicitly aligned layouts, fixed-array fields, bool and
integer widths without matching Oby scalar types. Macros, enum constants and
inline/static functions are not exposed as callable shared-library symbols.

Headers do not define ownership or buffer lengths. Optional `--hints hints.json`
provides those decisions. The fixture uses:

```json
{
  "functions": {
    "fixture_label": {
      "alias":"make_label",
      "parameters":{"prefix":"String"},
      "result":"String",
      "release":{"symbol":"fixture_label_release","context":0}
    },
    "fixture_sum": {
      "alias":"sum_bytes",
      "buffers":{"data":{"length":"size","access":"read"}}
    }
  }
}
```

A String input converts a `const char *` parameter to a borrowed NUL-terminated
view and rejects embedded NUL bytes. A String result is copied into an owning
Oby String; null results produce an error. `release` calls the specified void
function with the raw returned pointer after copying, including on allocation
failure. Optional `context` identifies a pointer argument in the **generated Oby
signature**, passed before the returned pointer. Without context the release
function takes only that pointer. Borrowed results omit `release`; mutable C
strings additionally require `borrowed_result:true` to choose that policy.

A byte-buffer hint collapses an unsigned-byte pointer and its immediately
following size_t-compatible length into one `byte[]` argument. `access:"write"`
checks that the buffer is writable; String buffer views cannot be passed to a
writer. No buffer data is copied. Other char pointers remain explicit raw refs.

## Libffi manifest

Generated packages contain:

```text
example/
  package.json
  bindings.oby
  lib/libexample.so
```

The schema is data only. A minimal export looks like:

```json
{
  "schema":1,"sdk":1,"backend":"libffi",
  "id":"example","version":"1.0.0","target":"x86_64-linux-gnu",
  "source":"bindings.oby","library":"lib/libexample.so","files":[],
  "types":{},
  "exports":[{
    "name":"example_add","symbol":"example_add",
    "signature":"(int, int) -> int",
    "parameters":["int","int"],"result":"int",
    "borrows_arguments":true,"returns_owned":false
  }]
}
```

Named structs in `types` describe `size`, `alignment` and `fields`, each with
`type` and byte `offset`. References use strings such as `ref<int>`. Byte-array
parameters may be `{"type":"byte[]","access":"write"}`. String result releases
use the same `release` object as hints. `symbol` defaults to `name`. Only the
default C calling convention and fixed-arity functions are supported.

The host validates layouts using libffi and computes structural Oby ABI hashes
from declarations. Optional `abi_hash` must be an exact 16-digit matching hex
value. The frontend compares the checked source layout with that hash; runtime
binding compares the serialized import hash, signature and ownership flags.
`returns_owned` is true only for copied String results, and arguments are
borrowed. Metadata does not substitute for matching the upstream header/build.

Paths are package-relative and cannot contain absolute paths, backslashes, `.`
or `..` components. `files` lists additional runtime dependencies to distribute.
The generator copies the primary library; add companion files to the manifest
and package when needed. The host does not rewrite the system loader's search
path. Use relative RUNPATH such as `$ORIGIN`, or installed dependencies.

## Compile and distribute

```sh
build/oby -check path/to/example.oby
build/oby path/to/example.oby
mkdir -p dist
build/oby --compile path/to/example.oby dist/app.obc
build/oby --run-bytecode dist/app.obc
build/oby --bundle path/to/example.oby dist/app
./dist/app
```

Checking, emit/disassembly and LSP read only declarations. Compiling/bundling also
avoid loading native code, but copy required runtime files. LSP rereads project
metadata on document checks and watched-file notifications. Prepared libffi call
interfaces are built once per host/package instance; calls use aligned scratch
storage. Small calls use stack scratch; larger calls use checked temporary heap
storage, released on success and on errors. Requested String results allocate
their own Oby storage.

Execution loads used packages on the caller/main thread. Libraries remain loaded
through VM/global cleanup. Startup failures unwind open libraries and prepared
metadata. OS library constructors execute when libraries load, so runtime loading
is execution of trusted native code.

Project setup/loading/mutation/destruction requires exclusive host ownership.
After setup, declaration and resolver metadata may be read concurrently. SDK
package instances reject overlapping/reentrant calls; use separate instances
when independent state is needed, subject to upstream library and host-service
thread safety. Direct libffi bindings use immutable prepared call metadata and
per-call scratch, but their ABI declarations do not establish C function thread
safety or device affinity. See [SDK contracts](native-sdk.md#embedding) and
[runtime contexts](runtime-contexts.md).

Artifacts record exact package IDs/versions and portable manifest paths, covered
by the image integrity fingerprint. Distribute the entire output directory:

```text
dist/
  app                    # or app.obc
  native/example/1.0.0/
    package.json
    lib/libexample.so
```

Executable consumers need no source, headers, compiler, libclang, adapter or
separate libffi installation. Dynamic applications need their companion shared
libraries; static archive linking remains future work. Artifact paths are
resolved beside the artifact regardless of working directory. Identical files
are reused; different contents under one package ID/version are rejected.
Generated package directories reject symlinks; deployment writes manifests last.
Include the [libffi license notice](../vendor/libffi-LICENSE.txt) with binaries.

The current bytecode target has a 64 KiB register-frame range, including locals,
arguments, alignment and temporaries. Large values may require several copies
and can reach that bound sooner than their type size suggests. For reference-only
access to a large C pointee, use an explicit binding such as
`ref<Huge> view = huge_view()`. This keeps the address without materializing the
whole pointee. Wide byte counts/field offsets have a 32-bit target range; metadata
nesting, node and JSON-size budgets are separate resource limits.

## SDK adapters

Custom conversions can still use `backend:"sdk"` (also the legacy default when
`backend` is omitted). Such manifests use `adapter` instead of `library`, and
exports carry precomputed structural `abi_hash` values rather than libffi type
descriptions. The adapter exports `oby_native_package_v1` and
`oby_native_package_version_v1`. Descriptor, ID, version, SDK, target, services and
complete export metadata are checked. See [native SDK](native-sdk.md).

## Fixture

```sh
bash compile.sh
bash compile.sh native-fixture
build/oby build/native-ffi-fixture/example.oby
```

This compiles the ordinary upstream test library and copies pre-generated Oby /
JSON bindings. Regenerate those bindings from its header with `tools/bindgen.py`
and `tests/fixtures/native_ffi/hints.json`. The old SDK fixture remains available
with `bash compile.sh native-sdk-fixture` and
`build/oby build/native-fixture/example.oby`.

A runnable walkthrough is in [examples/native-ffi](../examples/native-ffi/README.md),
including header generation, a precompiled-library option and bundling.

The [raylib example](../examples/raylib/README.md) downloads a released library,
generates a focused binding and opens a real window on Linux/WSLg.

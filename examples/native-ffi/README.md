# Calling a C library with self-contained bindings

`main.oby` needs only:

```oby
use "vendor/fixture/bindings.oby"
```

The generated binding contains `extern "C" "lib/libfixture.so" { ... }`, ordinary
struct declarations and actual C pointer types. No project or package JSON file
is required. The example explicitly converts Strings with `to_cstr()` and
`String::from_cstr()`, releases the C-owned returned text, passes a byte buffer
address and length, and destroys its foreign resources.

## Run (Linux / WSL)

From the repository root:

```sh
bash compile.sh
python3 examples/native-ffi/prepare.py
build/oby examples/native-ffi/main.oby
```

Preparation needs Python and libclang (`python3 -m pip install libclang==18.1.1`),
or the existing local installation under `build/native-tools`. Set
`OBY_LIBCLANG_PYTHON_PATH` for another module location. By default preparation uses
GCC to compile the ordinary upstream fixture library, not a binding adapter.
With an already compiled matching library, no C compilation is needed:

```sh
python3 examples/native-ffi/prepare.py --library /path/to/libfixture.so
```

For your own library, adapt the header, library and function selection in
`prepare.py`. The reusable generator is `tools/bindgen.py`.

Preparation generates only these required consumer files:

```text
vendor/fixture/
  bindings.oby
  lib/libfixture.so
```

Consumers need no headers, Python, libclang, compiler or JSON configuration.
The generated vendor directory is ignored by Git.

## Bundle

```sh
mkdir -p build/native-ffi-example/dist
build/oby --bundle examples/native-ffi/main.oby build/native-ffi-example/dist/example
build/native-ffi-example/dist/example
```

Distribute the whole `dist` directory, including its `native` library directory.
The executable includes libffi and the C declarations. No Oby source or JSON
sidecar is needed at runtime. See the [package guide](../../docs/native-packages.md).

# Oby 0.14: direct C calls with libffi

Ordinary C packages can now use `backend:"libffi"` and load the upstream shared
library directly. The new author-only `tools/bindgen.py` emits Oby and JSON from
a C header without generating/compiling adapters. See
[native packages](native-packages.md) for commands and supported types/hints.

Oby source/reference/ownership syntax and image format 20 remain unchanged.
Existing SDK packages are still supported. Libffi packages need an Oby 0.14
runtime; an older embedded runner does not implement this package backend.

Building the standard host now requires libffi development headers and a static
archive. It is statically linked into `oby` and its embedded runner. Consumers
need no extra libffi installation. Set `LIBFFI_CFLAGS` / `LIBFFI_LIBS` for custom
builds. The frontend and VM archives contain no libffi or loader dependency.

`bash compile.sh native-fixture` now builds the adapter-free fixture under
`build/native-ffi-fixture`; use `native-sdk-fixture` for the original adapter
example under `build/native-fixture`. Windows symbol loading has a platform shim,
but the overall Windows executable/build/bundle port is not complete.

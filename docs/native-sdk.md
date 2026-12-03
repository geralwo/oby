# Native package SDK, version 1

Reusable C packages can now be discovered and loaded by the CLI and LSP.
Custom SDK adapters remain separate shared libraries. Ordinary C exports use
libffi with generated data-only bindings; static application package linking
remains a subsequent phase. See the
[package guide](native-packages.md) for manifests, commands and distribution.

## Public boundary

An adapter includes `sdk/native_package.h` and its upstream C header. The SDK
includes the plain layout-description types in `interface/native_abi.h`. These
headers contain no `VM`, frontend `Type`, String structure, allocation header,
or compiler dependency. Distribute both public headers together.

`ObyNativePackageV1` declares a package ID, SDK version/descriptor size, pointer
size/endian requirements, required host services, immutable exports, and open /
close callbacks. Each export supplies its Oby-facing name/signature, borrowing
and owned-result flags, structural call ABI, and callback. Use unique native
prefixes (the fixture uses `fixture_`); public Oby aliases can be shorter.

The callback receives package state and a host-service table explicitly:

```c
const char *call(void *state, const ObyHostServicesV1 *host,
                 void *arguments, void *result);
```

Return NULL for success or a message valid through return to the host. Use a
constant or package-state buffer, never a local stack buffer. The host copies
package errors into the calling runtime context before releasing the instance's
call guard and reporting/unwinding. Another thread cannot overwrite that copy.
Adapter state and services remain explicit.

The package owner keeps the descriptor, code, dependencies, and host-service
context alive through VM execution and global cleanup. Destroy the VM first,
then the package instance. Open failures must publish any partial state through
`out_state`; the host copies the error before invoking close on that state.
Resources without published state cannot be unwound by the host.

## Host services

Services expose String bytes/length, create owned Oby Strings, release unfinished
String results, and obtain byte-array views. Handles remain opaque to adapters.
A byte view requested with `OBY_NATIVE_BYTES_WRITE` rejects read-only storage.
A read view does not grant mutation rights. Views borrow storage for the native
call and must not be retained or used after a resize/free.

A String view has a trailing NUL, but its explicit length can include embedded
NULs. The fixture rejects embedded NULs for its C-string convenience API. Null
and empty Strings are distinct. Adapters choose explicit library-specific
policies rather than changing Oby's String representation.

Returned C strings are copied through `string_create`, then released using the
matching library function, including when conversion fails. If a call fails
after creating an Oby String but before returning it, release that unfinished
result through `string_release`. On success, write the handle to `result`; its
owned-result declaration gives it ordinary Oby cleanup. Do not free successful
results again in the adapter.

## ABI verification and calls

The adapter describes the Oby argument/result representation with
`NativeAbiFunction`, `NativeAbiType`, and `NativeAbiField`. Descriptions include
scalar kind/width, pointer/reference shape, nested field offsets, size,
alignment, array element layout and the argument block's tail padding. This
is distinct from the upstream C ABI when the adapter performs conversions.

Package initialization validates these descriptions and computes fingerprints.
The frontend independently describes the actually checked extern types and
rejects changed layouts even when type names and signature text still match.
Images carry the fingerprint; runtime binding compares it, signature and
ownership flags again before executing instructions. No layout hashing or
type discovery occurs on each native call. Built-in/legacy custom declarations
may use ABI hash zero; SDK package imports require a matching nonzero hash.

Include the real C header and use `_Static_assert`, `sizeof`, `_Alignof` and
`offsetof` to verify the C views. Read arguments with `memcpy` into aligned C
locals, since the VM's argument registers may be unaligned. Inputs and result
overlap: read all required arguments before writing the result. Let the target
C compiler implement the real function/structure calling convention.

Version 1 does not represent recursive ABI description graphs, unions, bitfields,
varargs or callback ABIs. Required unsupported layouts must be rejected, not
approximated. ABI fingerprints detect accidental mismatches; this interface is
for trusted compiled native code, not a sandbox for native binaries.

## Embedding

`native/package.h` implements the standard host side:

1. Obtain an immutable package descriptor from a statically linked getter.
2. Call `native_package_create` with host services and an error buffer.
3. Merge `native_package_catalog(instance)` declaration data with the desired
   standard catalog before frontend checking.
4. Supply a NativeHost that resolves imports from the package and standard host.
5. Compile to an artifact, free frontend/source/catalog storage, then run the VM.
6. Free VM/global state before `native_package_destroy(instance)`.

`NativeHost.resolve` returns a `NativeBinding` with context, an optional legacy
uniform `NativeFn`, and its invocation callback. Standard natives use the legacy
function slot; package bindings use explicit package context. The VM owns the
binding table but not package state. A caller can deliberately share a package
instance for serialized calls, or create separate instances for isolated state
across VMs. The standard SDK host rejects overlapping or recursive calls on one
instance before entering adapter code or writing the result. It does not silently
block a callback behind an active native call. Independent instances can overlap;
the adapter must protect any shared library globals and obey library/device
affinity. Idle migration is allowed only if the adapter and service context permit
it. This adds no SDK descriptor fields or image-format changes.

Setup, open, close, and destruction require host coordination. In particular,
finish all users and VM cleanup before destroying an instance; its call guard
does not protect a freed object or extend library/service lifetimes. Do not load
or mutate a NativeProject while its VMs execute. Error pointers returned by the
host are borrowed from the calling runtime context until its next native call or
disposal; copy them if longer retention is needed. VM errors already copy them.

For declaration-only tooling, supply manifest/data catalogs without creating a
runtime package instance. The frontend itself never initializes a library. The
CLI and LSP read JSON declarations; only execution loads the adapter.

## The fixture

`tests/fixtures/native_sdk/fixture.c` is compiled into a separate static C library.
`adapter.c` is compiled independently against only the SDK and `fixture.h`;
`native_package_test.c` links both artifacts into an embedding host.

`bindings.oby` describes inline points, opaque manual handles, statistics,
String conversion and byte buffers. `example.oby` exercises them. Run it through
the standard CLI after `bash compile.sh native-sdk-fixture`:

```sh
build/oby build/native-fixture/example.oby
```

The builder also creates separate shared libraries and JSON declarations for
the CLI integration tests; consumers use these prebuilt files without a C compiler.

Tests cover independent package state across two VMs, caller-thread identity,
struct arguments/results, manual create/destroy balance, C-string release on
conversion failure, read-only buffers, errors, compiler teardown and image
reload. They also reject wrong SDK/target/service tables, missing exports,
changed flags/layouts, duplicate exports and partial initialization failures.
The allocation-failure test walks every package-construction allocation.

The fixture passes ASan/LeakSanitizer and UBSan including alignment checking.
The VM uses unaligned-safe scalar/pointer accesses for its byte-addressed registers.
Run the complete suite with `bash compile.sh test`. The fixture binaries are
built under `build/native-sdk-fixture-*`; no upstream source is compiled into
the VM library or frontend library.

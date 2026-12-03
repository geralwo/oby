# Oby 0.12: native package host SDK

Oby source/reference semantics remain unchanged. Recompile raw bytecode and
bundles for image format 19: native import records now include a structural
call-ABI fingerprint, also covered by the import-table integrity hash.

For embedding hosts, `NativeHost` now contains context and a resolver returning
`NativeBinding` by value. The binding holds its own context, an optional legacy
uniform `NativeFn`, and an invocation callback. VM execution invokes that bound
entry directly. An all-zero binding means unavailable/incompatible. Existing
custom hosts must migrate their resolver and invocation callback; see
`tests/program_boundary_test.c` for a minimal example.

`NativeDecl` gains `abi_hash`. Legacy built-in/custom declarations can initialize
it to zero; package declarations carry checked nonzero layout hashes.

The SDK and standard package host are documented in [native-sdk](native-sdk.md).
Package loading/discovery from the CLI, header generation and raylib bindings
remain subsequent phases; no new package CLI command is claimed by this release.

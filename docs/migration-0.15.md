# Oby 0.15: large inline structs

The 255-byte struct limit is removed from the language frontend, native package
reader and header generator. Structs retain their inline layout and value-copy
semantics. Reference and ownership syntax remain unchanged; no implicit boxing,
object header or ownership registry is added.

Recompile raw bytecode and bundles for **image format 21**. New wide opcodes
consume an extra 64-bit payload containing a 32-bit byte count and 32-bit offset.
The compiler keeps compact operations wherever their existing operands fit.
Conditional skips of a wide successor use TEST_WIDE_SKIP, selected statically;
ordinary TEST encodings and handlers remain unchanged.

Disassemblers, import remapping, image validation and cleanup ranges understand
instruction boundaries. Payloads are not instructions or valid branch targets.
The standard runner must match the new image version; rebuild the embedded
runner when updating the development tool.

The bytecode target still uses 16-bit register addresses and enforces a 65,536-byte
frame limit including parameters, alignment, results and temporaries. It reports
unrepresentable operands rather than truncating them. This is a target storage
limit, not a 255-byte language struct limit. Reference-only large layouts need
not be materialized: use `ref<Huge> view = get_huge()` when retaining a pointer.
Wide byte counts and field offsets are unsigned 32-bit; existing object/global
allocation and artifact limits still apply.

Libffi validates large natural C layouts and uses aligned invocation scratch.
Calls exceeding the small scratch threshold allocate temporary storage, freed
on every success/error path. String ownership and C release hints are unchanged.
The native SDK callback/descriptor version stays 1.

For embedding tools, instruction iteration must use opcode_words rather than
incrementing a PC by one unconditionally. Structural validation is available as
bytecode_validate; it is not a complete hostile-bytecode memory verifier.
Frontend Symbol.slot now uses ptrdiff_t for checked offsets and the local sentinel;
external frontend consumers should rebuild against current headers.

Validation includes a 4.8 KiB C struct passed/returned by value, a 72 KiB C layout
accessed by reference, globals beyond 64 KiB, and copy/field operations whose
payloads resemble opcodes. See tests/large_struct_package_test.py and
tests/wide_bytecode_test.c for the executable cases.

A tight small-copy microbenchmark currently shows a timing regression despite
unchanged compact bytecode; investigation is recorded in
`plans/issues/compiler-vm/large-struct-compact-performance.md`. No claim of
unchanged application performance is made from the compact encoding alone.

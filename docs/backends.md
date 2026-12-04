# Compiler, bytecode target and runtime

Oby 0.10 separates language semantics, bytecode generation and execution.
The `oby` development executable coordinates these libraries. `oby-run` is a
runtime-only executable and is the template for bundled applications.

```text
Source -> language frontend -> checked AST -> bytecode target -> artifact
                                                               |
                                  native host -> VM <-----------+
```

## Boundaries

| Component | Public API | Owns or consumes |
|---|---|---|
| Language frontend | `compiler/frontend.h` | Source, AST, types, diagnostics and ownership semantics |
| Bytecode target | `backend/bytecode.h` | Lowers checked semantics into the shared bytecode contract |
| Artifact | `bytecode/program.h`, `bytecode/image.h` | Functions, constants, names, destruction metadata and native import declarations |
| VM | `vm/vm.h` | Executes artifacts on the calling thread using a supplied `NativeHost` |
| Standard native host | `native/native.h` | Implements I/O, strings, numbers and other native services |
| Development CLI | `src/main.c` | Coordinates frontend, target, host and VM |
| Runtime CLI | `src/runner.c` | Loads bytecode/bundle payloads and runs the VM |

The frontend has no bytecode or VM dependency and never registers native
implementations. The target depends on the frontend's checked semantics and the
bytecode contract, not VM execution state. The VM and image reader have no
compiler dependency. The shared value representation in `core/` is an ABI
contract, rather than a reference to frontend types.

`NativeCatalog` is declaration data supplied to the frontend. The bytecode target
copies only referenced declarations into the artifact and remaps call operands
to local import indices. A `NativeHost` resolves those declarations by name,
signature, flags and any nonzero ABI fingerprint to implementations when execution starts. Runtime registry order is
irrelevant, and missing/incompatible imports produce a runtime error before
application instructions execute. A host can implement these callbacks without
linking the built-in native registry at all.

Source `extern "C"` blocks additionally collect checked C declarations in the
frontend. The development-tool glue in `native/source.c` converts only referenced
declarations to host data and attaches it before the frontend is freed. That
file is excluded from both the frontend and runtime source manifests. The image
stores the data; its runtime host reads it without importing the compiler.

## Ownership and threads

`bytecode_generate` returns an owned `BytecodeProgram`. Its function names,
constant strings, native import names/signatures and destruction schemas are
independent of the frontend arena and source buffers. Free the frontend and
source immediately after generation. After successful `vm_prepare` (or the first
`vm_run`), the VM retains the artifact's shared storage. The host can then call
`bytecode_program_free` or `image_free`; code, constants, imports and schemas stay
alive through VM/global cleanup. Before preparation, the wrapper owns that
lifetime. Manually assembled unmanaged functions remain the host's responsibility.

The target keeps descriptor-ID caches privately; the language `Type` model holds
no bytecode destructor IDs. Hosts needing destruction IDs use
`drop_schema_find(schema, "TypeName")`; missing/ambiguous names give `DROP_NONE`.
Retaining a schema alone still does not retain program constants or callable code.

The CLI may use a larger-stack compiler worker for recursive frontend/target
passes. That worker returns the artifact and releases the frontend. The VM,
native calls and runtime cleanup execute on the main thread, for both source
scripts and bundled applications. Embedded VMs execute on their caller's thread.
Independent VMs can execute concurrently using immutable shared artifact storage;
each VM admits one thread at a time and permits synchronous native callbacks on
that thread. See [runtime contexts](runtime-contexts.md) for entry and host rules.

## Commands and distribution

```sh
bash compile.sh                 # build the single-file development tool (runtime template built internally)
bash compile.sh runtime         # build only oby-run; no compiler/prelude build
bash compile.sh frontend        # build liboby-frontend.a without VM/native code
bash compile.sh vm              # build liboby-vm.a without frontend/standard host

build/oby program.oby
build/oby --compile program.oby program.obc
build/oby --run-bytecode program.obc
build/oby --bundle program.oby program
./program
```

Distribute only `oby` for development and bundling. The build first creates an
independent runtime-only executable, then embeds its bytes as a resource inside
`oby`. `--bundle` writes that embedded template plus the application bytecode;
it does not copy the combined toolchain or require an `oby-run` sidecar. The
runtime's dependency graph stays separate, and applications contain no compiler,
bytecode generator, LSP or embedded prelude source. Prelude/import code required
by the program is bytecode. Bundled applications run without the development tool
or their source files.

`OBY_RUNNER` remains an optional override for a custom compatible runtime.
`build/oby-run` is an internal/optional build artifact, useful for runtime-only
embedding and tests; it does not need to ship with `oby`. The generated binary
resource and its generator are development-build inputs, not VM dependencies.
The combined tool can also execute an artifact directly with `--run-bytecode`.

Raw `oby-run` preserves process arguments, including its executable/artifact
path. Bundled applications preserve their own argv and ignore compiler options.
The current executable bundling implementation remains Linux/ELF-specific.

## Image format 38

Bytecode image definitions and implementation live in `bytecode/`, shared by
producers and consumers. The header carries magic, version, an import-table
integrity hash, global storage size, function count and entry index. Function
records contain instructions, constants, captures and error cleanup intervals.
They also carry incoming parameter byte counts and an addressable-frame alignment
flag, allowing stable, aligned inline references without changing value-only frames.
Format 24 also stores checked concurrency effects, native-call reachability,
concrete parameter/capture transfer shapes, parameter loan summaries and immutable
global function dependencies. These records own their tables and function
references within the retained artifact; frontend pointers and live ownership
proofs are never serialized. Malformed flags, layouts and dependency references
are rejected. This metadata is a compiler contract, not a verifier or security
sandbox for arbitrary bytecode.
Format 25 adds concrete parameter and capture destruction indices so queued
worker inputs and moved environments can be cleaned up before VM entry or when
unstarted work is discarded. Owned results keep their schema/artifact alive through a result handle.
Format 26 adds spawn/join instructions and the Thread resource destruction kind.
Handles, pthread identities and live finalizer pointers are never serialized.
Format 27 adds recoverable thread outcome instructions and their resource
destruction kind. Join-result instructions carry a compiler-generated concrete
size/drop descriptor; failed or taken outcomes never produce an unprotected value.
Format 33 removes the additional synchronization resource kinds and instructions
introduced in formats 28–32. Its public concurrency resources are Thread and
ThreadOutcome. Rebuild previous images and bundles; old versions are rejected.
Format 34 adds the one-byte normalized bool value kind and distinct bool C ABI
descriptor. Comparisons/logical expressions have bool results; internal int32
comparison results are narrowed explicitly without overwriting adjacent storage.
Format 38 adds callback-scoped CVaList borrowing and the owned C formatting
operation. Its target-specific va_list layout participates in ABI fingerprints.

Format 37 adds typed C pointer calls and owning callback resources. Callback
signatures are artifact-owned declaration data; live bridges are created at
runtime. Function-pointer ABI fingerprints include parameter/result signatures.

Format 36 adds signed one-byte int8 operations and conversions.

Format 35 adds the uint16 value kind, with two-byte loads/stores, arithmetic,
comparisons and conversions. C `unsigned short` uses an unsigned two-byte ABI
descriptor; libffi's widened small returns are narrowed to the exact width.
Named destruction schemas/global cleanup tables and native import declarations
follow. Native records carry a name, nullable ABI signature, borrowing/owning
result flags and a structural call-ABI fingerprint. Names and schemas are owned data, not frontend addresses.

The image reader validates the stored import-table hash instead of consulting
a process-global registry fingerprint. The VM host performs native compatibility
binding. Older images must be recompiled. Format compatibility is not a
promise of cross-architecture ABI portability; producers and runners still need
compatible value layouts and native interfaces.

This separation does not introduce the gated two-level interpreter, X-form,
JIT or C binding generator. Mixed inline structs are supported as compile-time
value layouts; see [language](language.md#5-structs). The remaining
backend and binding work can build on these boundaries independently.

The VM reserves its bounded register-stack capacity once, rather than moving a
live stack with realloc. Address formation and raw reference reads/writes use
explicit bytecode operations. Only addressable locals require aligned slots;
raw pointer targets are never interpreted as Oby objects by those operations.

Native hosts now resolve each import to a `NativeBinding`: per-binding context,
optional legacy uniform function, and an invocation callback. The VM only owns
that table. Package descriptor validation, host services, state and C ABI
fingerprinting live outside the VM; see [native SDK](native-sdk.md).


The standard executable's host layer now reads project/package manifests and
loads versioned shared adapters. Compiled artifacts carry portable package
requirements, resolved beside the artifact. This orchestration lives in
`src/native`, outside both independent archives; the VM still receives only
its `NativeHost`. See [native packages](native-packages.md).


Ordinary C packages use the standard host's libffi backend. Layout metadata and
prepared call interfaces live in `src/native/foreign.c`; aligned invocation
scratch isolates C ABI values from byte-addressed VM registers. Libffi is
statically linked into the development tool and its embedded runner, with no
libffi dependency in either independent archive. SDK adapters remain available
for custom conversion and embedding needs.


Image format 21 adds wide operations with a second 64-bit word containing
unsigned 32-bit size/offset operands. Compact encodings remain available.
Instruction consumers skip payload words explicitly; conditional wide skips
are selected during compilation. Wide execution is isolated from the compact
interpreter dispatch table. Frame-relative register addresses remain 16-bit,
with explicit frame/operand diagnostics. See [0.15 migration](migration-0.15.md).

Named extern blocks are frontend declaration scopes using existing static member
resolution. Their qualified struct types contribute the same structural C ABI
fingerprints. The tool attaches original C symbol names to artifact imports;
there is no runtime namespace object or extra function dispatch for qualified C
calls. The VM remains independent of the namespace syntax.

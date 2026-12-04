# Libclang first: incomplete types, AST traversal, and an Oby binding generator

Status: approved for implementation on 2026-12-04. The user requested a
subagent to implement the plan under the primary agent's review. Unresolved
language choices still require the user's decision before implementation.

This changes the order of [the raylib plan](full_raylib_and_threading.md): make
libclang usable from Oby first, then use it to build a reusable header-binding
generator and complete raylib. The original raylib acceptance gates still apply.

## Progress: pinned baseline and incomplete declarations

The existing variadic checkpoint is committed as `1b58f3c`. Pinned libclang18.1.1
preparation now verifies nine upstream clang-c headers, the exact Linux wheel
and library, runtime version and required exports. Inputs/provenance remain under
`build/libclang/`. A header-compiled C oracle confirms Cursor32/align8, Type24/8,
CXString16/8 and SourceLocation24/8, and visits16 main-file cursors through the
actual library, including signature/layout queries and cleanup.

The agreed `type Name` syntax is implemented with distinct incomplete identities.
References work in direct C calls, typed cfunc/Callback signatures, struct fields
and nested pointers. Unknown-layout value storage, reads, construction, arrays,
function values and cross-handle substitutions are rejected. Generated source
preserves public handle aliases and image format40 preserves the new native
metadata capability. Existing top-level declaration/name rules apply.

Verification: **399 tests pass**, frontend/VM archives build, and the independent
handle fixture passes source, emitted source, imported namespaces, saved images
and relocated bundles. Focused ASan/UBSan/leak checks pass semantic/metadata
cases and the sanitized CLI handle fixture. LSP navigation/hover checks and
**22 editor corpus cases** pass; the bundled Zed grammar is rebuilt.

Next: pointer-array and C-enum representation gaps, then the Oby AST walker.
This checkpoint does not yet provide an Oby libclang walker or binding generator.

## Progress: C pointer arrays and enum ABI

Inline C pointer arrays now use existing `struct ref<T>[N]` packed storage;
function-pointer elements preserve their cfunc signature. Existing packed
indexing remains compile-time only. Source C enum arguments, results and fields
use the target integral base, including unsigned32 high values and uint64 max.
The bootstrap generator emits every member explicitly, preserving aliases and
flag values without adding new enum syntax. Enum layout dependencies resolve
before struct/C-signature layout consumes them. Image format41 records enum
native descriptors; malformed non-integral enum descriptors are rejected.

Verification: **401 tests pass**, both archives build, focused ASan/UBSan/leak
checks and the sanitized pointer/enum fixture pass. Fixtures cover enum callbacks,
pointer array struct callbacks, native writes, constant-index reads, rejection of
dynamic/out-of-range indexes, argv pointer storage and relocated artifacts. The
actual pinned libclang minimum binding generates and checks; an Oby smoke probe
passes all four public structs through real APIs and a C visitor callback.
A clean checkout containing only this checkpoint builds and passes the focused
semantic/metadata and C-oracle runtime/artifact fixtures, independently of the
user's uncommitted enum member-access changes.

The explicit bootstrap `--function` selection may now name included declarations
(e.g. CXString helpers); default discovery remains main-file only. A later
naming pass must diagnose/adapt C tag/typedef namespace collisions such as
`typedef struct H *H;` rather than emit duplicate Oby names.

## 1. Intended result and boundaries

Deliver these milestones in order:

1. A direct libclang binding and an AST walker written in Oby, covering the
   functions requested by the user.
2. A binding generator written in Oby that uses that binding, produces ordinary
   Oby C declarations, and reports unsupported input explicitly.
3. Generate and verify the complete pinned raylib binding, then integrate it
   into FactionWars under the original plan's acceptance gates.

Use reusable compiler/FFI facilities throughout. The production path calls
libclang directly; it does not depend on a C shim or CLI AST JSON dump. Small C
programs are appropriate as independent ABI test oracles.

The initial execution target remains Linux x86-64 System V, including WSL.
Native Windows distribution and arbitrary C++ bindings are separate work.
Supporting header generation does not mean every C extension is supported:
unions, bitfields, unusual alignment and other unsupported constructs must be
reported, never silently approximated.

Keep the agreed general-purpose Thread API. This work adds no cancellation,
Shared, Atomic, channel, scheduler, or new threading API.

## 2. Current state to preserve

- Committed: native bool/int8/uint16, inline arrays of supported value types,
  by-value C structs, typed `cfunc<Fn>`, owning `Callback<Fn>`, and scoped
  `CVaList` formatting.
- In progress in the worktree: direct C variadic calls, promotions, libffi
  variadic preparation, generator changes, editor grammar and a runtime fixture.
  This still needs final regression checks, documentation and a clean checkpoint.
- Existing `tools/bindgen.py` uses Python's libclang interface. Keep it as a
  bootstrap/reference tool until the Oby replacement passes parity checks.
- Current generator gaps include inline arrays of pointers, enum mapping, and
  preserving distinct incomplete struct types rather than erasing them to void.
- The workspace also contains user enum and FactionWars changes. Preserve them
  and keep feature commits separate; do not reset or stage unrelated edits.

Declaration counts from raylib inventory are signature coverage, not proof of
usable bindings or completed integration.

## 3. Agreed incomplete-type syntax

The user accepted a type declaration with no definition, replacing the proposed
`opaque` keyword:

```oby
type CXTranslationUnitImpl
type CXTranslationUnit = ref<CXTranslationUnitImpl>
```

Meaning: the named type exists, but its storage layout is unknown. Its references
can appear in variables, fields, parameters and results. The incomplete value
itself cannot be constructed, dereferenced into a value, inspected for fields,
used by value, or used where a known element size is required.

Different incomplete declarations retain different identities. Do not silently
convert between their references. Preserve existing explicit pointer conversion
rules and null handling; do not add a new conversion policy here.

Preserve the C declaration faithfully. In particular, libclang declares
`CXIndex` and `CXClientData` as `void*`, so those remain aliases of `ref<void>`.
`CXTranslationUnit` points to a named incomplete struct and uses the form above.
`CXCursor`, `CXType`, `CXString` and `CXSourceLocation` have public storage layouts;
they must be represented as real C-compatible structs, not incomplete handles.

If later completing a declared type, declaration scope, or another interaction
requires rules beyond existing type behavior, present the concrete choice to
the user before implementing it. Generic incomplete declarations and unrelated
type-system extensions are outside this first milestone.

## 4. Implementation sequence and gates

### A. Establish the checkpoint and pinned libclang inputs

- Finish verification/documentation of the already-written C variadic changes
  and checkpoint only their changes. Do not expand this into further raylib work.
- Pin matching libclang 18.1.1 headers and the available Linux library. Record
  origin, hashes, target triple, compiler arguments and resource/include paths.
- Keep downloaded/build artifacts under `build/`; provide reproducible preparation
  rather than relying on one developer's cache or absolute paths.
- Inventory the requested entry points and their transitive public types.
- Build a C oracle for sizes, alignments, field offsets, enum representation,
  and struct argument/result behavior, including the visitor callback.

Gate: reproducible inputs and an exact list of observed blockers. Do not assume
layout from pointer size or make unverified portability claims.

### B. Implement incomplete type declarations

- Add `type Name` parsing and a distinct incomplete type identity in semantic
  analysis. Permit references while rejecting operations requiring its layout.
- Preserve identity through aliases, imported scopes and C signatures. Include
  negative tests for mixing references to different incomplete declarations.
- Update AST cloning/printing/source emission, compiler metadata, LSP and editor
  grammar where needed. Preserve identity through images and relocated bundles.
- Test accepted declarations/reference calls and useful diagnostics for invalid
  by-value storage, construction, field access and size-dependent operations.

Gate: a small independent C fixture passes handles through direct calls without
inventing a struct layout; invalid uses fail at their source locations.

### C. Close the public-layout and enum gaps exposed by libclang

- Support the inline pointer arrays present in CXCursor, CXType and
  CXSourceLocation using a reusable representation with exact C ABI layout.
  Check existing packed storage first. Preserve pointer ABI classification;
  replacing such fields with integer/raw-byte blobs is not sufficient.
- Preserve enum values and use the actual target C enum representation for
  arguments, results and fields. Build on the user's existing enum implementation.
- Handle nested pointers needed for parser arguments, including `const char**`.
  Keep backing strings and pointer storage alive across the C call.
- Extend the bootstrap generator to emit incomplete types, pointer-array fields,
  aliases and enum declarations as these capabilities become available.

Language decision gate: if pointer-array storage or C enum mapping needs new
syntax, implicit conversions or ownership rules, show a small example and ask
the user before implementing that choice. Layout plumbing that fits existing
language rules does not need a new API.

Gate: C-derived layouts and bidirectional call/callback round trips pass for all
four public libclang structs, including nested array fields and enum results.

### D. Bind the requested libclang API and run the first Oby walker

Bind the following direct C entry points and their required types/constants:

| Purpose | Entry points |
| --- | --- |
| Lifetime and parsing | `clang_createIndex`, `clang_disposeIndex`, `clang_parseTranslationUnit`, `clang_disposeTranslationUnit`, `clang_getTranslationUnitCursor` |
| Traversal | `clang_visitChildren`, `clang_getCursorKind`, `clang_getCursorSpelling` |
| Header filtering | `clang_getCursorLocation`, `clang_Location_isFromMainFile` |
| Types | `clang_getCursorType`, `clang_getTypeSpelling`, `clang_getCanonicalType` |
| Layout | `clang_Type_getSizeOf`, `clang_Type_getAlignOf`, `clang_Cursor_getOffsetOfField` |
| Function signatures | `clang_Cursor_getNumArguments`, `clang_Cursor_getArgument`, `clang_getCursorResultType` |
| Strings | `clang_getCString`, `clang_disposeString` |

- Use a named visitor function and a named visitor function-type alias, wrapped
  in the existing `Callback<Visitor>` owner. Pass `callback.pointer()` and the
  existing C client-data argument to `clang_visitChildren`.
- Keep the owner alive until traversal returns. Use the existing synchronous
  callback path; libclang traversal does not require Thread or new thread APIs.
- Respect Break/Continue/Recurse results and filter system-header declarations
  using the requested main-file location check.
- Copy returned C string bytes before disposing their CXString; release every
  CXString, translation unit and index on success and existing error paths.
- Treat layout error codes and unavailable argument counts explicitly; field
  offsets are reported in bits, not silently interpreted as bytes.
- Bind the small diagnostic API subset needed to explain parse failures. Keep
  raw C functions available rather than adding an unrequested wrapper framework.

Gate: an Oby example parses a fixture header, walks declarations and prints names,
kinds, signatures and layout facts matching the C oracle. Included-header
filtering, visitor control flow, invalid input and cleanup are tested. Source,
saved image and relocated bundle execution all pass.

This completes the first usable libclang milestone. It does not yet claim an
Oby binding generator or a complete binding of every libclang function.

### E. Build the binding generator in Oby

- Start from the walker and add only the libclang queries needed for generation:
  typedef/pointee/array/function types, qualifiers, enum values, declarations,
  variadic status, calling conventions and dependency tracking.
- Separate AST discovery, type/declaration modeling, validation and source
  emission so library-specific names do not affect general FFI rules.
- Accept header, shared-library path, target and compiler arguments. Reuse the
  current generator's supported package conventions and selection behavior.
- Emit deterministic ordinary Oby source, reachable dependent types, aliases,
  constants, C functions and callback signatures. Preserve C ownership obligations;
  do not infer a release function from a name or hide a borrowed pointer's lifetime.
- Report unsupported declarations with locations and reasons. A requested API
  must not disappear silently from a successful generated package.
- Handle preprocessing/constants to the extent required by the pinned raylib
  header. Macro expressions that cannot be represented must be accounted for;
  libclang traversal alone is not a general macro evaluator.
- Compare output semantics and C layout probes against the existing Python tool
  and independent C fixtures. Retain the Python tool until parity is demonstrated.

Gate: the Oby tool generates bindings for a small header covering scalars,
structs, inline arrays, handles, enums, aliases, callbacks and variadic functions.
The generated consumer compiles and executes from a relocated package without
Python, headers or libclang installed. Libclang remains an authoring dependency.

### F. Return to the full raylib goal

- Run the Oby generator over the pinned raylib 6.2 header. Reconcile every public
  function, type/alias, enum/member and active macro with the inventory.
- Close remaining reusable gaps with user review of any new language choices.
- Satisfy the original plan's foreign-buffer, callback lifetime, audio, graphics,
  distribution and FactionWars integration gates. Report hardware checks that
  could not run explicitly.
- Preserve the game's current work and existing binding conveniences when
  replacing its partial binding with the verified complete package.

Gate: the original raylib completion criteria pass. A generated declaration count
alone does not close this milestone.

## 5. Verification and review discipline

For each compiler/runtime change, run focused independent ABI and diagnostic
tests, then the full suite and frontend/VM archive builds. Update grammar tests
when syntax changes. Run ASan/UBSan/leak checks for native ownership and separate
TSan checks when concurrency code changes; identify third-party instrumentation
limits. Avoid broad threading refactors for a synchronous AST visitor.

Record completed gates, evidence and remaining blockers in this file. Keep the
original raylib plan linked rather than duplicating its entire history. Before
adding scope, connect it to a failing milestone check. Ask about actual language
decisions using concrete code examples, not speculative API extensions.

The user approved implementation after review. This does not preapprove the
unresolved language choices identified above.

## References

- [Original raylib/threading plan](full_raylib_and_threading.md)
- [Current callback contract](../docs/c-callbacks.md)
- [Current va_list contract](../docs/c-va-list.md)
- [Clang 18.1.1 libclang tutorial](https://releases.llvm.org/18.1.1/tools/clang/docs/LibClang.html)
- [Pinned Index.h](https://github.com/llvm/llvm-project/blob/llvmorg-18.1.1/clang/include/clang-c/Index.h)
- [Pinned CXString.h](https://github.com/llvm/llvm-project/blob/llvmorg-18.1.1/clang/include/clang-c/CXString.h)

# Complete raylib bindings, typed parameter packs, and general-purpose threading

Priority update (2026-12-04): the user requested libclang before raylib and a
plan for review before further implementation. See [the libclang-first plan](libclang_first.md).
The raylib goal and acceptance gates below remain in force; the linked plan
proposes the new sequence and records the agreed `type Name` incomplete declaration.

Status: implementation in progress; inventory, typed parameter packs, and the
runtime-context/callable-entry foundation, compiler concurrency summaries, and
scoped helper/capture proofs, isolated host entry, owned tasks and initial
language Thread spawn/join and recoverable outcomes are implemented.
Native bool, int8, uint16 and their C ABI/bindgen mappings are implemented below.
Bindgen supports inline C arrays and typed C function pointers; owning callback
bridges support reentry and checked foreign-thread contexts.

Implementation started after checkpoint commit `4e35a25`. API inventory work is
in `d7e7c91`; typed parameter packs are implemented as described below. Further
C ABI support, variadics/va_list, audio integration and full raylib generation
remain pending.

### Progress: direct C variadic calls

Source C declarations now accept a final `...` after at least one fixed parameter.
Calls specialize native imports by promoted argument signature: narrow integers
and bool promote to int, float to double; explicit data/cfunc pointers are accepted.
Managed values, aggregate tails and bare null are rejected. Variadic declarations
must be called directly; ordinary named Oby wrappers remain available.

The runtime validates fixed-parameter metadata and promoted tails, fingerprints
both the complete signature and fixed count, and uses ffi_prep_cif_var. Source
emission, generated packages, editor grammar and image format 39 are updated.
C oracle tests cover register/stack arguments, zero tails, scalar conversions,
C pointer/callback tails, signature deduplication and malformed descriptors.
The real pinned TraceLog/TextFormat fixture exercises direct C varargs together
with CVaList logging callbacks. Verification: **397 tests pass**, both archives
build, and focused ASan/UBSan/leak checks pass for variadic diagnostics/metadata,
native alignment, CVaList borrow failures and callback language entry. The
sanitized CLI also passes generated C and pinned raylib variadic fixtures.
The editor grammar has **21 passing corpus cases**.

This completes signature generation for all 619 pinned raylib functions in the
working inventory, not the full types/constants/audio/game acceptance gates.
See [direct C variadic calls](../docs/c-varargs.md) for the public contract.

### Progress: CVaList borrowing and owned formatting

The user approved CVaList and CVarArgs::format after reviewing a named logging
callback example. CVaList is a scoped, non-owning value received from a C callback;
formatting uses target-specific va_copy/va_end and produces independently owned
String bytes, including embedded NULs. The initial target is Linux x86-64 System V.
The ABI hash includes va_list size/alignment and format 38 records the new operation.

The existing parameter-loan analysis now checks all CVaList parameters. Local
aliases and verified scoped helpers are accepted; returns, fields/arrays,
references, captures, indirect unproven retention and thread transfer are rejected.
Runtime borrow recognition is callback/thread-local and cannot dereference an
expired or foreign-thread token. C declarations retain their explicit borrow
contract; CVarArgs::format preserves the original list even when formatting twice.

Bindgen now uses canonical function parameter types, fixing C array adjustment
(including va_list) without changing inline array fields. Inline va_list storage
is explicitly rejected. Typed logging pointers preserve the CVaList signature
through generated source, images, emitted source and relocated applications.

C oracles verify GP/SSE/overflow areas, original-list preservation, empty/long/NUL
output, scoped forwarding to a C v-function, wrong-thread/expired borrowing and
formatting allocation failures. A real pinned raylib TraceLog callback formats
on the source thread and a C-owned thread. **395 tests pass**, and both archives
build. The refreshed inventory generates/checks **617/619** function declarations;
only direct C variadic calls (TraceLog/TextFormat) remain signature blockers.
ASan/UBSan with leak detection and ThreadSanitizer pass the new borrow/language
and allocation-failure cases plus the existing callback/concurrency suite. The
sanitized CLI passes the generated C and actual raylib logging fixtures.

### Progress: typed C pointers and owning callback bridges

The user approved `cfunc<Fn>` and `Callback<Fn>`, then approved `error()` and
`trace()` for retained callback failures. The compiler distinguishes a raw C
pointer from an Oby callable, validates C-compatible signatures and preserves
signature-sensitive ABI fingerprints. Direct pointer calls and pointer fields,
arguments/results, source emission, editor type highlights and source-only
package metadata are implemented. Format 37 owns the new instructions/schema.

Callback owns the executable bridge and moved callable/captured graph. The
existing transfer proof now has an ownership-only entry for retained synchronous
callables, without requiring worker body/native effects. Same-thread callbacks
reenter the original VM. C-owned threads use preallocated isolated contexts,
immutable function dependencies and scoped C input borrows after validating the
existing artifact concurrency contracts. Unreviewed globals/native effects are
rejected remotely, and overlapping calls on different threads fail safely.

Failures return safe zero C results, propagate to synchronous Oby callers, and
retain the first error/trace for synchronized polling. Active destruction is
rejected and deferred beyond the observed outer C call (or host VM close for
unobserved callers). Native registration/removal remains the upstream API's
responsibility: raw pointers do not retain owners or automatically unregister.

Tests cover C ABI/register/stack marshalling, narrow scalars and aggregates,
retained pointers, owned closures, nested C calls, foreign pthread entry, scoped
pointer writes, global-effect rejection, errors, images/emitted source/relocated
bundles, host entry after producer disposal, allocation/executable-bridge failure
and active-destruction cleanup. A real pinned raylib SaveFileText callback passes
registration, invocation and removal without creating a physical file.

Verification: **392 passed, 0 failed**; standalone frontend/VM archives build.
ASan/UBSan with leak detection and ThreadSanitizer pass the callback host,
language/ownership, active-cleanup and allocation-failure cases plus the existing
concurrency/runtime suite. The generated C fixture also passes the sanitized CLI,
including the real pinned file callback. A clean checkout with only this patch
builds and passes callback source and generated C/relocated-artifact fixtures.

The pinned inventory now generates and compiler-checks 616/619 declarations.
The remaining signature blockers are TraceLog/TextFormat C variadics and the
logging callback's target-specific CVaList borrow. This remains declaration
coverage: constants, opaque identity, foreign-buffer views, audio real-time
validation and final package/FactionWars acceptance gates are still outstanding.

### Progress: signed byte scalar interoperability

The user approved general `int8` (-128 through 127) with existing integer rules.
It has signed one-byte VM arithmetic, conversion, comparisons, shifts, storage,
C ABI descriptions and libffi calls. Bindgen maps signed scalar C char and
signed char to int8; plain character strings/arrays remain byte storage, while
explicit signed-char pointers preserve their signed element type.

Regression coverage exercises boundary diagnostics, arithmetic and sign extension,
adjacent fields, arrays/references, Thread results, generated C calls, relocated
images/bundles, and the actual pinned raylib TextSplit delimiter. Character
literals keep their existing byte type: use int8(',') for a signed delimiter.
Image format 36 records the additional signed-byte kind.

### Progress: shared C struct typedef names

The generator preserves the first public typedef name for each reachable C struct
and emits additional public names as ordinary Oby type aliases. This fixes the
Vector4/Quaternion name replacement without duplicating C storage or inventing
a distinct type. Regression coverage passes aliases across generated C calls,
inline arrays, images, emitted source and relocated bundles.

The refreshed pinned inventory and generation check cover 607 of 619 function
declarations; the remaining 12 involve function pointers (10) or C variadics (2).
This is declaration coverage, not the finished binding: constants, opaque identity,
foreign-buffer views, callback/varargs semantics, audio and game integration still
need their acceptance gates. Int8 passed the regression suite, C-oracle tests and
ASan/UBSan and ThreadSanitizer concurrency checks, including actual TextSplit.

### Scope correction: keep the general-purpose Thread API

The user explicitly narrowed concurrency work to `Thread::spawn`, typed joining
and result retrieval. The additional Shared, Atomic, Channel and cancellation
APIs have been removed, including their compiler/bytecode/runtime support and
dedicated tests. Mutex/ConditionVariable and automatic cancellation are outside
this plan. They must not be reintroduced as raylib prerequisites.

Thread owner cleanup waits for completion and disposes any untaken result. It
does not request a stop or forcibly terminate a worker. Retain typed packs,
exclusive argument/capture transfers, owned results, recoverable outcomes,
independent VM contexts and the internal synchronization needed for correctness.
Keep the general compiler fixes for fresh branch/loop transfers and evaluating
resolved method receivers once. Format **33** rejects the removed resource
formats, preventing old synchronization instructions from being reinterpreted.

Verification: **375 passed, 0 failed**. The Thread example agrees under source,
saved-image, standalone-runner, bundle and emitted-source execution. Independent
frontend/VM archives build. ASan/UBSan with leak detection and TSan pass the
retained Thread/worker, ownership-proof, runtime-context, callback, I/O and native
concurrency tests. Checks also cover fresh branch/loop inputs, chained results,
the absence of removed prelude types and rejection of an old format-32 artifact.

Raylib creates its own audio thread. Completing the binding requires safe C
callback entry and lifetime management on that thread; it does not require an
Oby cancellation or synchronization library. Any new public language/API design
must be discussed with the user before implementation.

### Progress: inline C arrays through existing packed storage

- Bindgen now generates deterministic, reused inline helper types with the
  existing `struct Element[count]` syntax. Nested arrays and arrays of inline
  structs remain inside their parent record. Plain `char[N]` is byte storage,
  preserving bytes including 255 independently of scalar-char signedness.
- Existing source C descriptors and libffi layouts represent those helpers as
  nested structs. No compiler feature, new public array API, adapter library or
  image-version change was needed. Pointer-element, flexible and variable-length
  arrays and metadata-budget violations fail explicitly. Packed indexing keeps
  its current compile-time-index rule; dynamic foreign views remain pending.
- C fixtures verify large/nested records, unsigned-short and boolean arrays,
  character buffers, pointer mutation, namespace generation, deterministic output,
  and small float arrays passed/returned in SSE registers. Actual pinned raylib
  probes verify VrDeviceInfo, VrStereoConfig and BoneInfo layouts and values.
- Full workspace suite: **384 passed, 0 failed**. Array integration also passes
  under ASan/UBSan with leak detection, including relocated saved images/bundles
  and emitted-source round trips. Guide: `docs/c-inline-arrays.md`.
- Refreshed inventory has 606 of 619 functions without a known type blocker;
  all 606 ordinary declarations were generated and compiler-checked in a
  temporary Raylib namespace package, leaving the user's FactionWars binding
  untouched. Remaining function categories: 10 callbacks, 2 variadics, and the
  scalar char delimiter of TextSplit. The int8/char mapping decision is pending
  user input. Public aliases/constants and final coverage/package work remain;
  this does not establish a complete or shipped raylib binding.

### Progress: uint16 and unsigned-short interoperability

- Added the user-approved general `uint16` scalar: 0–65535, two-byte storage and
  alignment on the pinned target. Literals are range checked, preserving
  conversions widen implicitly, and `uint16(value)` explicitly keeps the low
  16 bits of an integer. The scalar constructor reuses the existing numeric
  conversion instruction and works in workers without a new native-call API.
- Added exact-width VM loads/stores, arithmetic, unsigned comparisons, bitwise
  operations, shifts and conversions. Unsigned multiplication uses a wide
  unsigned intermediate to avoid signed C overflow. Array and function storage
  cannot be silently reinterpreted at another scalar width.
- Bindgen maps C `unsigned short` to uint16 in values, fields and pointers.
  Libffi small-result handling now extracts two-byte results. C oracle tests
  cover mixed layouts, pointer/array mutation, alignment, register overflow
  arguments and relocated artifacts. A compiled probe against the pinned
  raylib.h verifies the actual Mesh layout and by-value calls with indices
  0, 32768 and 65535. No raylib-specific compiler/runtime handling was added.
- Format **35** adds the uint16 value kind. Full workspace suite: **383 passed,
  0 failed**. Source, saved bytecode, standalone runner, bundles and emitted
  source agree; frontend/VM archives build. ASan/UBSan with leak detection and
  TSan pass the scalar/Thread/runtime tests. C ABI and actual Mesh probes also
  pass through an ASan/UBSan compiler/VM. Guide: `docs/uint16.md`.
- Refreshed inventory: 576 of 619 functions have no known type blocker.
  Remaining categories overlap: 16 integer-width cases (char storage), 30 inline
  array cases, 10 function-pointer cases and 2 variadic calls. The next ordinary
  ABI work is inline C arrays, including character-array storage; aliases and
  constants, callbacks/variadics, audio and final package integration remain.

### Progress: native bool and C boolean interoperability

- Added one native `bool`, true/false literals and a one-byte canonical 0/1
  representation matching C `_Bool` on the pinned target. C parameters, results,
  pointers and mixed struct fields use this same type through generated bindings.
- Recorded the user's C-style implicit numeric conversion choice: zero is false,
  nonzero is true, bool converts to numeric 0/1, and comparisons/logical operators
  return bool. Integer conditions remain accepted. Floating truth tests happen
  before truncation, including NaN/infinity; logical operators short-circuit.
- Kept byte distinct. Value conversions do not reinterpret array storage or
  function parameter/result layouts. Arithmetic promotes boolean operands;
  comparison operators may return bool or the legacy int. Internal int32
  comparison results are staged before narrowing so adjacent byte storage is safe.
- Added a distinct bool C ABI descriptor/fingerprint and FFI normalization for
  scalar and aggregate arguments/results. Bindgen no longer rejects C bool
  parameters/fields. Old manually written byte result declarations still work.
- Format **34** carries the bool value kind. Tests cover typed/default/generic
  values, arrays, packed fields, references, comparisons, short-circuiting, numeric
  conversions and Thread inputs/captures/results. C oracle tests verify scalar
  and aggregate ABI, offsets/alignment, overflow arguments, pointer writes,
  normalization, generated bindings and relocated bytecode/bundles. Source
  emission and frontend/VM archive builds agree. Guide: `docs/bool.md`.
- Validation: **380 passed, 0 failed** in the existing workspace. ASan/UBSan
  with leak detection and TSan pass the bool/Thread/runtime regressions; the C
  ABI integration also passes through an ASan/UBSan compiler/VM. An isolated
  checkout verifies 376 tests without the unrelated enum edits; two lexer tests
  require the existing ignored `examples/lexer/lexer.oby` fixture and cannot run
  there. Both pass in the workspace suite. The refreshed raylib inventory has no
  C-bool blocker: remaining type categories are integer widths (37 functions),
  inline arrays (30), function pointers (10) and variadic calls (2), overlapping.
- The remaining ordinary C ABI work starts with narrow integers, then the other
  array/alias/constant/view generator gaps. Callback, variadic and audio gates
  remain pending. No new threading APIs are part of this milestone.

### Progress: runtime contexts and callable entry

- Added explicit execution contexts for arena selection, native/I/O errors,
  interpolation scratch, random streams, and debug poison. Ambient contexts are
  thread-local and release caches at thread exit. Nested callable entry uses a
  fresh context and restores its caller's state.
- Added `vm_prepare`, reentrant `vm_call`, copied `VMError` messages/traces, and
  checked `vm_close`. Callback failures unwind only their own frames. Native
  argument/result pointers remain stable across nested calls and large frames.
- Independent VMs can overlap execution; a VM rejects concurrent entry from a
  different thread and can migrate while idle under host synchronization. The
  tests synchronize inside native dispatch to establish actual overlap.
- Managed bytecode storage and destruction schemas use atomic reference counts.
  After successful preparation, frontend/source/program/image wrappers can be
  disposed while the VM retains code, constants, imports, and schemas. NativeHost
  resources still belong to the host. Image format **23** stores concrete return
  sizes and destruction metadata; old artifacts require recompilation.
- Serialized registry registration and stable immutable catalog snapshots remove
  registry publication races. Native invocations run without the registry lock.
  Allocation statistics are thread-local; optional VM counters are atomic.
- Fixed native argument/frame alignment, including direct calls, function-value
  thunks, bound methods, concatenation, and interpolation. Owned borrowed call
  arguments are preserved before aligned parameter relocation. An existing empty
  String path now avoids passing a null buffer to zero-length `memcpy`.
- Full suite: **361 passed, 0 failed**. Separate frontend and VM archives build.
  Focused ASan/UBSan with leak detection and TSan cover context isolation,
  concurrent registry growth, schema retention, native alignment, recursive
  callable entry, closures, owned inputs/results, failure cleanup, wide returns,
  artifact disposal, and VM admission/migration. On this WSL host, TSan requires
  per-process `setarch x86_64 -R` to avoid its startup mapping conflict.
- API/lifetime rules: `docs/runtime-contexts.md`. Reproduction scripts and logs
  remain under `build/runtime-context-*` and `build/runtime-foundation-*`.
- This foundation milestone does not establish language-level concurrency
  safety. The native audit continues in the milestones below; host resource
  lifetime and graphics/audio affinity still need checked boundary metadata.
  Language Thread APIs, checked concurrency
  boundaries, libffi callbacks, C varargs/va_list, and full raylib generation are
  still pending.

### Progress: shared stdout

- Kept stdout's buffer process-wide and synchronized complete buffered calls,
  direct `io::write` calls to stdout, and explicit flushes with one mutex. The
  combined flush/write operation preserves ordering across both output paths.
- Added a six-thread regression covering concurrent small buffered writes,
  writes larger than the buffer, direct writes, and frequent flushes. It verifies
  exact record counts, payload integrity, and contiguous large calls.
- Full suite: **362 passed, 0 failed**. The output regression and foundation
  tests pass ASan/UBSan with leak detection and TSan. Direct-call coverage uses
  overlapping native arguments/results, matching VM dispatch. Separate frontend
  and VM archives build successfully.
- Input read-ahead requires separate resource-aware handling, implemented in
  the next milestone. Terminal and SDK contracts are addressed below.

### Progress: descriptor input buffering

- Replaced the unsynchronized fixed sixteen-slot read-ahead table with pinned
  per-descriptor state and per-descriptor operation locks. A short registry lock
  protects lookup/lifetime; blocking I/O and descriptor-lock waits never hold it.
  Reads, seek/tell, and native close serialize on the same descriptor. Raw writes
  remain independent so blocked socket reads permit duplex writes.
- Unread bytes survive native context disposal, OS thread exit, idle VM
  migration, and originating VM disposal. Empty unused state is reclaimed;
  close clears unread data before descriptor reuse. More than sixteen buffered
  descriptors retain full read-ahead behavior.
- Fixed failed seek discarding buffered bytes, and character-read errors now
  record errno consistently. Descriptor-state allocation failures preserve ownership
  and position and return the correct scalar/pointer failure representation.
- Added concurrent line-consumption coverage, mixed read methods, VM migration
  and disposal, relative offsets, failed pipe seeks, fd reuse, forty buffered
  descriptors, and injected allocation failures. A blocked-pipe test observes
  prefix consumption before verifying independent-descriptor progress; a socket
  variant verifies same-descriptor duplex writes can also progress.
- Validation: **364 passed, 0 failed** in the full suite. Focused ASan/UBSan
  with leak detection and TSan pass the new concurrency/allocation tests and
  existing runtime foundation tests. Separate frontend and VM archives build.
- Host contracts and limits are in `docs/runtime-contexts.md`: descriptor
  lifetimes/aliases, raw host I/O, multi-call transactions,
  caller-owned buffers, and cancellation still need caller coordination or later
  language-level checks. Terminal and SDK/device contracts are addressed below;
  language Thread APIs remain pending.

### Progress: terminal and SDK ownership contracts

- Terminal modes remain process-device state, with serialized mode changes,
  saved termios state, and explicit/exit-time restoration. Application code owns
  session lifetime and multi-call mode/output sequences; VMs do not receive
  independent terminal devices.
- SDK instances reject concurrent or recursive export invocation before entering
  adapter code. Independent instances can overlap. Copied package errors belong
  to the caller's runtime context, avoiding cross-thread error-buffer overwrites.
  Descriptor fields, SDK version, and image format are unchanged.
- Documented exclusive project/package setup/loading/mutation/destruction,
  borrowed code/service lifetimes, idle migration subject to adapter affinity,
  shared upstream globals, and immutable prepared libffi metadata with per-call
  scratch. Direct ABI declarations do not establish C function thread safety.
- Full suite: **366 passed, 0 failed**. Focused ASan/UBSan with leak detection
  and TSan pass the new tests and existing runtime foundation tests. An isolated
  PTY verifies actual termios restoration during concurrent mode changes. SDK
  tests cover active-call and recursive rejection,
  independent-instance overlap, sequential migration, and copied error isolation.
  Separate frontend and VM archives build successfully.
- Contracts are recorded in `docs/runtime-contexts.md`, `docs/native-sdk.md`,
  `docs/native-packages.md`, and the corresponding public headers. Next is
  checked transfer/borrow/effect metadata and language concurrency boundaries;
  Thread, C callbacks/varargs, and full raylib generation remain pending.

### Progress: removed deprecated Input

- Per the user's correction, removed the deprecated Input class, its native
  decoder/registration/cleanup, decoder-only stdin helper, tests, and current
  documentation. Removed Terminal::SelectBox and the dependent legacy snake/2048
  examples rather than retaining compatibility code; these can be rebuilt in Oby.
- Terminal mode controls, descriptor I/O/read-ahead synchronization, and SDK
  instance guards remain independent and supported. The isolated PTY concurrency
  test now covers terminal behavior alone. Historical decoder hardening was
  superseded by this removal; it is not a remaining threading prerequisite.
- Validation: **364 passed, 0 failed** after dropping the obsolete class and
  decoder tests. Remaining runtime/terminal/SDK tests pass focused ASan/UBSan
  with leak detection and TSan. Frontend and VM archives build, and a standalone
  script can define and construct its own Input type without a prelude collision.

### Progress: compiler concurrency metadata

- Added backend-independent effect/transfer requirement flags and compiler
  summaries for concrete functions, including instantiated generics and packs.
  Stable direct functions/aliases form a call graph; effects propagate through
  recursive cycles. Mutation/address exposure and unknown dispatch fail closed.
- Recorded mutable globals, unreviewed natives, indirect calls, borrowed captures,
  moved captures needing alias proof, reference memory, unknown construction,
  and main-thread native effects. Ordinary single-threaded code remains valid;
  rejection is an opt-in checked-consumer operation with a source witness.
- Native review metadata must match exact declaration/signature/ownership/ABI
  data. Missing, mismatched, or malformed contracts remain unreviewed. These
  reviews are not yet serialized/runtime-validated and approve no spawn API.
- Recursive type-shape queries distinguish inline, owning, callable, borrowed,
  and erased/unknown storage, including references inside aggregates. They do
  not infer exclusive ownership from an owning binding: outstanding-alias and
  scoped-borrow escape proofs remain mandatory before exposing Thread.
- Guide: `docs/concurrency-analysis.md`. Next: integrate checked transfer/borrow
  proofs, artifact/runtime contract validation, immutable worker dependencies,
  and the pthread-backed language APIs. Thread APIs remain pending.
- Validation: **366 passed, 0 failed**. Focused ASan/UBSan with leak detection
  and TSan pass the new effect/transfer tests and runtime foundation tests.
  Frontend/VM archives build independently. Collection uses per-Sema generations
  to avoid repeated AST/instance walks; failed reruns invalidate old summaries.

### Progress: scoped transfer proofs

- Added opt-in checks for proposed ownership handoffs over concrete functions or
  program regions. Each request carries the actual stored type after ordinary
  conversion, preventing a reference argument from being mistaken for a scalar
  copy or an owning graph.
- Tracked fresh graph roots, owner/moved capabilities, lexical aliases, and
  projected loans. Accepted fresh local data graphs, direct moves, completed
  lexical borrows, inline copies, and immutable program String constants.
  Parent reads/writes/captures after a checked handoff are rejected; independent
  reinitialization remains valid. Reference stores do not retire their loans,
  and field/buffer projections never become owners when a lender leaves scope.
- Rejected unproven helper/capture/container escapes, caller parameter aliases,
  dynamic branch/loop transfers, projection extraction, manual/raw owners and
  callable environments. Constructor/default-field expressions cannot invoke
  unverified helpers while silently retaining a fresh receiver or child graph.
- Added positive/negative handoff cases and allocation-failure coverage for
  partial analysis state. Ordinary reference semantics are unchanged. The proof
  does not emit a runtime transfer or expose Thread APIs.
- Guide: `docs/concurrency-analysis.md`. Next: checked borrow/helper and callable
  environment contracts, then artifact/runtime integration and the pthread-backed
  APIs. Preserve evaluation order and implement every proved handoff exactly once.
- Validation: **368 passed, 0 failed**. Focused ASan/UBSan with leak detection
  and TSan pass the new proof/allocation tests and existing runtime foundation
  tests. Frontend and VM archives build independently. Regressions include
  implicit reference conversions into calls/fields/arrays, conditional aliases,
  partially constructed graphs, zero-count repetition initializers, multiple
  handoffs, repeated-transfer rejection, and safe scalar copying from a borrow.

### Progress: scoped helpers and callable environments

- Added per-parameter loan summaries for reads, inline/graph writes, retention,
  returned aliases, consumption and unknown behavior. Stable helper calls are
  checked transitively; scalar copies carry no lender. Recursive loan cycles,
  native/dynamic calls and allocation failures fail closed. Alias unions include
  loop-back retention; each analysis generation invalidates cached facts.
- Transfer proofs now admit verified scoped reads/inline writes before handoff.
  Array intrinsic arguments use their actual element storage types, including
  implicit reference conversions into borrowed-element containers.
- Added direct callable publication proofs over moved capture graphs. Inline
  captures copy, immutable constants retain artifact lifetime, and managed
  captures need explicit moves from proven owners with no live parent aliases
  at publication. Body summaries retain transitive helper capture requirements.
  Native calls remain blocked pending native lifetime/runtime contracts.
- Thread APIs remain pending. Next: artifact-owned contract metadata,
  runtime validation and worker dependencies, then pthread-backed language entry
  with exact handoff/result cleanup and rollback on failure.
- Validation: **369 passed, 0 failed**. Focused ASan/UBSan with leak detection
  and TSan pass helper, closure, allocation-failure and runtime foundation tests.
  Frontend and VM archives build independently. Allocation injection covers
  capture edges and lazy helper summaries without leaving cached approval.

### Progress: artifact contracts and isolated worker entry

- Image format **24** owns concrete function, parameter and capture summaries,
  native-call reachability and stable global function dependencies. Tables and
  referenced code outlive frontend/image wrappers through artifact retention.
  Loading rejects malformed masks, layouts, dependency references and old images.
- Added `vm_prepare_worker`/`vm_call_worker` for capture-free workers with inline
  inputs/results. Admission validates dependency graphs, initializes immutable
  function slots (including aliases and recursive calls), and never runs
  top-level code or resolves unrelated native imports. Worker VMs reject ordinary
  root/callback entry. Normal VM admission/error/unwind rules still apply.
- Runtime checks reject unverified effects, native calls even after a zero-effect
  review, mutable/undeclared globals and foreign dependencies. Admission failure
  leaves VM program/globals untouched and permits retry. Contracts trust compiled
  artifacts and do not provide a sandbox for arbitrary bytecode.
- Managed arguments/results, all published closure environments, native lifetime
  contracts, Thread and the language spawn/join API remain pending. Next:
  connect source transfer proofs to an explicit runtime publication transaction,
  rollback/cleanup and result ownership, then add pthread-backed language handles.
- Validation: **371 passed, 0 failed**. Focused ASan/UBSan with leak detection
  and TSan pass the new worker/admission/allocation tests and runtime foundation
  tests. Frontend and VM archives build independently. Image regressions cover
  malformed flags/layouts/dependencies, partial loader allocation failures,
  moved capture records, frontend/wrapper disposal, recursive dependencies,
  rejected ordinary worker-VM entry and calls from separate host pthreads.

### Progress: runtime ownership transactions

- Image format **25** adds concrete parameter/capture destruction indices.
  Added a one-shot `VMWorkerTask` host/compiler transaction for managed argument
  graphs, moved closure environments and independently owned result handles.
- Creation validates and allocates before clearing source owner slots. Failure
  preserves every source. Runtime graph checks reject overlapping mutable roots
  and buffers, cycles, borrowed views, arena/scratch storage, unsupported shapes
  and foreign constants; source proofs/host exclusivity remain mandatory for
  parent aliases that the runtime cannot discover.
- Queued tasks own committed inputs, retain borrowed-mode parameters through
  execution, and hand move parameters to ordinary VM cleanup only after accepted
  entry. Discarding an unstarted task, entry rejection and execution failure clean up the correct
  owners. Moved captures extracted into results are not destroyed twice.
- Successful result handles pin artifact/schema storage independently of task,
  frontend and wrapper lifetimes. Task execution/result take are one-shot and
  active tasks reject close. OS thread publication still requires host coordination.
- Native/raw-reference effects, borrowed/unknown/callable value shapes and
  unverified helper captures remain blocked. Next: connect source proofs to
  emitted owner disarming, pthread launch/failure handling and result adoption
  for language Thread spawn/join. Native lifetime contracts remain pending.
- Source proofs preserve concrete object destruction types even through borrowed
  worker parameters; an ordinary base-view conversion cannot erase a derived owner.
- Validation: **372 passed, 0 failed**. Focused ASan/UBSan with leak detection
  and TSan cover task ownership, moved captures, rollback/allocation failures,
  cleanup before and after VM entry, loaded images, unaligned slots, retained
  results and runtime foundation tests. Frontend and VM archives build independently.

### Progress: language Thread spawn/join

- Added the trusted prelude `Thread<T>` handle, compiler-checked
  `Thread::spawn(inputs..., worker)` and `join()`, including void and managed
  results. Every concrete spawn region runs the source transfer proof after
  ordinary ownership/effect analysis. Guarded argument blocks preserve cleanup
  through evaluation, packet creation and launch failure; result adoption moves
  ownership into the joining VM without copying managed graphs.
- Added pthread-backed resource control blocks with atomic execution references.
  Explicit join reports copied worker errors/traces and rejects repeat joins.
  Owner cleanup joins unjoined workers and discards untaken outcomes. Handles
  cannot be constructed or subclassed and cannot cross worker boundaries yet.
- Image format **26** adds spawn/join opcodes and the resource destruction kind.
  The compiler, independent VM archive, standalone runner and bundled runner use
  the same runtime. OS handles and live finalizer pointers are never serialized.
- Named workers, moved closures, stable dependencies, inline/mixed inputs,
  unaligned argument slots, managed results, void returns and borrowed join
  method values are covered. Source checks reject aliases, unsafe captures,
  globals, unreviewed calls, argument mismatches and access to private primitives.
- Guide: `docs/threading.md`. Recoverable `join_result()`, native lifetime
  contracts for foreign callbacks remain pending.
- Validation: **374 passed, 0 failed**. Focused ASan/UBSan with leak detection
  and TSan pass language/runtime tests, allocation/launch failure injection and
  the runtime foundation suite. Independent frontend/VM archives build. The
  thread example agrees under source execution, image execution, `oby-run` and
  the bundled runner. Runtime tests synchronize two pthread starts, exercise
  owned and void results, error traces, repeat joins and unjoined cleanup.

### Progress: recoverable thread outcomes (step 5)

- Added `Thread<T>.join_result()` and opaque `ThreadOutcome<T>` with `ok()`,
  copied `error()`/`trace()` Strings, and checked one-shot `value()` extraction.
  Worker failures become inspectable outcome data; explicit extraction of a
  failed value propagates the recorded error/trace. Void and null successes
  are supported without void fields/locals or failure sentinels.
- Outcomes own successful values and retain artifacts independently of thread
  handles, frontend/image wrappers and VMs. Untaken values are destroyed on
  outcome cleanup. Join/result-join share one claim; value extraction has a
  separate mutex-protected claim. Wrong-layout/artifact extraction leaves the
  value available. Outcome allocation/mutex/OS join failures preserve the join.
- Direct opaque runtime methods with a checked ownership-return primitive
  establish owned result roots. Joined/extracted graphs can move to another
  worker while old moved bindings remain invalid; ordinary factories, indirect
  result calls, and live aliases remain unproved/rejected.
- Image format **27** adds outcome resource destruction and query/extraction
  instructions with concrete layout descriptors. Private primitives, opaque
  constructors/subclasses and cross-worker resource restrictions are enforced.
- Step 5 is narrowed to the implemented spawn/join/result API and its
  ownership and cleanup checks. Additional concurrency APIs are outside scope.
  Steps 6–9 (ordinary C ABI/generation, callbacks/variadics, audio/hooks, complete
  raylib package validation) remain the agreed route to full reusable coverage.
- Validation: **375 passed, 0 failed**. Focused ASan/UBSan with leak detection
  and TSan pass the new outcome, owned-result pipeline and runtime foundation
  tests. Fault injection covers allocation, mutex initialization and OS join
  failures with a valid retry. Independent frontend/VM archives build; source,
  raw images, `oby-run` and bundles agree. Tests cover failed/duplicate value
  extraction, null/void success, mixed join modes, aliases, independent error
  copies, retained outcomes and cleanup after wrapper/VM disposal.

### Progress: baseline and API inventory

- Checkpoint `4e35a25` preserves the starting compiler/runtime, FactionWars, and
  this plan. Baseline `bash compile.sh test`: **353 passed, 0 failed**.
- `examples/raylib/inventory.py` inventories preprocessed header declarations,
  native exports, existing binding names, layouts, and current type blockers
  without loading the library. Reports contain input SHA-256 hashes.
- The cached 6.2 header contains **619 functions**, **70 typedefs**, **21 enums**
  with **305 members**, and **54 active macros**. All 619 function symbols exist
  in the bundled FactionWars library; 28 have current native declarations.
- Reachable blockers affect 24 functions for bool parameters/fields, 30 for inline
  arrays, 37 for integer widths, 10 for callbacks, and 2 for C varargs. Categories
  overlap; 535 functions have no identified type blocker. This does not assert
  that all 535 already generate or that their ownership contracts are audited.
- Fixture tests verify missing symbols, unknown bindings, alias layouts, nested
  type blockers, enum values, macro categories, preprocessing configuration,
  deterministic output, malformed-header failure, and absence of native loading.
- After integrating the inventory regression test, `bash compile.sh test`:
  **354 passed, 0 failed**. No core language or runtime implementation changed.
- Generated inventory output stays under `build/raylib/`; recreate it with the
  command in the raylib example README. ABI probes, game runtime baseline, full
  binding generation, callbacks, and threading remain outstanding. Pack progress
  is recorded in the next section.

### Progress: typed parameter packs

- Implemented the agreed `<R, Args...>`, `Args... inputs`, `(Args...) -> R`, and
  `operation(inputs...)` forms, including named function-type aliases, empty
  packs, explicit type arguments, mixed types, fixed leading/trailing parameters,
  and owning `move` packs.
- Expansions have explicit AST nodes and specialize into ordinary concrete
  signatures/calls. Interned compile-time type sequences preserve all type
  identities; long truncated display names cannot merge specializations.
- Generic aliases, variadic nominal types, generic methods, bound method values,
  nested closures, repeated expansions of one type pack, references, large inline
  values, and void forwarding are covered. Inference of multiple independent
  packs in one type list remains explicitly unsupported.
- Fixed two pre-existing generic/callable defects exposed by these tests:
  nested calls now capture their callable parameter, and static ownership checks
  visit concrete generic instances rather than treating them as uninstantiated
  templates. The latter fixes closure leaks and rejects invalid borrowed-to-owned
  generic returns. Existing generic fixtures/tutorials now state the appropriate
  move contracts; their program output is unchanged.
- Added positive tests and 19 independently checked diagnostic cases. Parser
  fuzzing now includes ellipses and a real pack program. AST clone/validation,
  source emission/dumps, round trips, and editor traversal understand expansions.
- Full suite: **357 passed, 0 failed**. Artifact integration: **11 checks** across
  source, stable emitted source, raw bytecode, relocated bundles, and long packs.
- ASan/UBSan with leak detection: positive pack execution and all diagnostic
  cases pass. Separate frontend/VM archives build successfully.
- Tree-sitter grammar regenerated; **20 corpus cases pass**. The committed Zed
  wasm grammar was rebuilt, and Neovim/tree-sitter/Zed highlight queries updated.
- Language guide: `docs/parameter-packs.md`. Reproduction logs/scripts stay under
  `build/parameter-packs-*`. This phase adds no Thread APIs, C varargs,
  callback support, or new bytecode opcodes/image format.

This consolidates the December 2026 design discussion. Sections marked **agreed**
record user decisions. **Implementation defaults** are concrete proposals for
carrying those decisions through the compiler and runtime; they are not claims
that the corresponding APIs already exist.

## 1. Goal and current state

Complete the FactionWars binding to the pinned raylib 6.2 `raylib.h` API on
x86-64 Linux, including WSL. This includes types, aliases, constants, ordinary
functions, C callbacks, variadic calls, and logging callbacks receiving `va_list`.
Build reusable language/runtime facilities rather than a game-specific workaround.

At the inventory baseline, the FactionWars package contained 28 functions, three structs, a Linux
shared library, and custom Color/Rectangle constructors. The cached 6.2 header
contains 619 `RLAPI` declarations; establish the authoritative preprocessed count
and actual exported-symbol inventory before treating that number as a coverage
target. The existing raylib demo deliberately generates a small subset.

Foundations at the inventory baseline (progress is recorded above):

- Named `extern "C"` scopes, libffi calls, source bindings, raw bytecode, and
  executable bundling already exist.
- Ordinary structs pass by value, including large and nested structs. Packed
  fixed-size values provide a foundation for inline C array fields.
- `tools/bindgen.py` parses headers through libclang. It currently rejects
  callbacks, varargs, fixed-array fields, and several scalar/layout forms.
- C bool results currently use byte; bool parameters and fields are unsupported.
- Each VM has its own globals and execution stack, but allocation selection,
  native errors, registration, and optional diagnostics contain process-global
  state. There is no supported general C-to-VM callback entry point.
- References are non-owning. Existing ownership cleanup does not prove all alias
  lifetimes. Heap captures normally borrow; move captures already have syntax.

This extends the completed source-binding work and the follow-ups deliberately
excluded from `source_native_bindings.md` and `c_library_bindings.md`. Preserve
their separation of frontend, bytecode, VM, and native host.

## 2. Agreed scope and design decisions

- Target the complete pinned raylib 6.2 public header, with limitations reported
  explicitly. Native Windows packaging is outside this project.
- Include real general-purpose OS threads, not only an audio callback workaround.
- Each thread has independent execution state. Mutable globals are not silently
  copied or shared; workers receive their explicit transferred inputs.
- Enforce safety at concurrency boundaries first. Build reusable lifetime/alias
  analysis without imposing a general reference-safety migration on existing
  single-threaded programs.
- Keep direct bindings to upstream raylib. Do not generate or require a
  raylib-specific C adapter. Generic runtime ABI and callback support is allowed
  and required.
- `Thread<T>` represents a worker whose result has type T. Joining waits and
  returns that typed result; `Thread<void>` has no value result.
- Spawn accepts inputs followed by the worker function. Named functions and
  inline function literals have identical safety requirements.
- Prefer named function-type declarations in documentation, using the existing
  `type Name = ...` spelling. The existing keyword-free spelling remains valid.
- Use typed parameter packs with the suffix `...` syntax described below.

Completion requires all phases below. A useful intermediate ordinary-function
binding must be described as partial until callbacks, varargs, and audio work.

## 3. Typed parameter packs

### Agreed syntax

```oby
type Operation<R, Args...> = (Args...) -> R

invoke := <R, Args...>(
    Args... inputs,
    Operation<R, Args...> operation
) -> R {
    return operation(inputs...)
}

double_number := (int number) -> int {
    return number * 2
}

answer := invoke(21, double_number)
```

- `<R, Args...>` declares a result type and a type pack.
- `Args... inputs` declares a corresponding value pack.
- `(Args...) -> R` expands types in a function signature.
- `operation(inputs...)` expands values into call arguments.
- Ordinary callers pass separate arguments without spread punctuation.
- Empty packs are valid. A generic parameter list has at most one type pack,
  placed last. A function parameter list has at most one value pack, which may
  precede fixed parameters such as the final operation.

### Implementation defaults

- Add a distinct ellipsis token; preserve `..` switch ranges and numeric lexing.
- Represent declaration and expansion nodes explicitly in the AST. Preserve them
  through cloning, validation, source emission, editor grammars, and LSP queries.
- Match trailing fixed parameters from the right, leading fixed parameters from
  the left, and bind the middle arguments to the pack. Check the worker signature
  against the inferred types and ownership modes. Do not guess by trying arbitrary
  argument partitions.
- Permit pack expansion in type-argument, function-type, and call-argument lists.
  Preserve order; evaluate every actual argument exactly once, left to right.
- Support `move Args... inputs` as an owning pack and `(move Args...) -> R` as
  the corresponding owning function-type expansion. Ordinary packs preserve
  ordinary borrowing semantics. Spawn transfers its stored arguments explicitly.
- Pack names are compile-time entities, not arrays or dynamically tagged tuples.
  Specialize to ordinary concrete parameter lists and calls.
- A pack is not a standalone runtime value. Runtime indexing, array spreading,
  fold expressions, and multiple independent packs are separate extensions.
- Reject defaults on packs and on trailing fixed parameters after a value pack.
  Diagnose mismatched lengths/types, missing trailing arguments, and unexpanded
  packs at their source locations. Infer R from the operation's return type,
  including void; permit explicit instantiation with an empty type pack.

Typed packs and C varargs are distinct: packs provide static specialization;
calling a C variadic function additionally needs C promotions and ABI handling.

## 4. Thread API and ownership

### Public API defaults

The following names establish the intended interfaces. Implement them as ordinary
prelude APIs backed by runtime facilities, with compiler-recognized ownership and
access contracts where necessary.

| Interface | Contract |
| --- | --- |
| `Thread::spawn(inputs..., worker)` | Starts a joinable OS thread and transfers its argument storage and owned callable environment. |
| `Thread<T>.join()` | Joins once and returns T; reports worker failure through the existing VM error path. |
| `Thread<T>.join_result()` | Joins once and returns a recoverable `ThreadOutcome<T>` with success/failure status and error text. |

Use structured result types for recoverable joins. Value extraction requires
success; do not encode failure as a null T or an ambiguous
sentinel. Thread failures include a copied error message and worker trace.
`join()` is the convenience operation that propagates the recorded error.

### Execution and lifetime rules

- Use pthreads for the initial target. Retain the current main-thread execution
  behavior for source programs and bundled applications.
- Share immutable program code and schemas; retain them until all workers and
  callback registrations have stopped. Give each execution context its own stack,
  frames, native error state, allocator selection, and cleanup state.
- Workers cannot read or write ordinary mutable program globals. Immutable
  constants and verified functions are accessible. Enforce this transitively
  through called functions, bound receivers, closures, and native-call effects.
- Spawn accepts inline transferable values, exclusively owned object graphs
  and immutable program data. Reject borrowed stack references, unprotected
  mutable heap captures and unknown transfer effects. Prove exclusive ownership
  before handing off stored arguments and moved callable environments.
- Ordinary assignment remains an alias under existing rules. Transferring an
  owner with outstanding or unproven aliases is rejected. Do not add blanket
  reference counting or change ordinary alias cleanup semantics.
- Existing raw refs remain programmer-managed outside checked boundaries.
  Arbitrary foreign C code cannot be proved safe: checked threading APIs accept
  native calls only with reviewed thread, borrowing, retention and lifetime
  contracts. Raw FFI is explicitly outside that guarantee.
- No detached threads initially. An unjoined handle joins at cleanup and
  discards its untaken result. A worker that never returns can delay shutdown;
  cleanup does not request cancellation. Reject self-join and repeated joins.
- Worker errors unwind worker-owned values. They do not unwind another
  thread's stack. Join propagates a recorded worker error; join_result exposes
  it as recoverable outcome data. Destroy each transferred graph exactly once.

### Runtime preparation

Audit all runtime and standard-native mutable statics, not just VM fields. Move
per-execution state into contexts or stack-scoped TLS bindings; make immutable
registries initialize once safely. Synchronize genuinely shared caches. Include
allocation statistics, poison lists, error buffers, native registration, regex,
I/O, socket, and library-loader state in the audit.

Introduce explicit checked transfer/borrow/effect metadata usable by the frontend
and runtime descriptors. Keep it independent of libffi and OS handles. Existing
native declarations without concurrency contracts are not implicitly thread-safe.

## 5. Direct C interoperability

### Scalars, layouts, pointers, and constants

- Add exact native scalar support needed by the header, especially unsigned
  16-bit mesh indices and C bool parameters/fields. The user selected one native
  Oby `bool` type compatible with C bool, with no separate C-only boolean type.
  `byte` remains unsigned 8-bit. The next concrete missing width in this header
  is `Mesh.indices`: C `unsigned short`. The user approved a general `uint16`
  with existing integer conversion rules. Additional narrow
  types are not implied prerequisites and need their own demonstrated use and
  language decision before implementation.
- Native `bool` has false/true values and canonical 0/1 storage. On the pinned
  Linux x86-64 target its size/alignment and parameter/result/field ABI must
  match C `_Bool`, verified against compiled C fixtures. Bindgen maps C bool to
  this same Oby type. Preserve normalization across native loads and calls.
- Preserve existing condition truthiness. The user explicitly confirmed that
  `if 1` remains valid; integer zero is false and nonzero is true. Adding `bool`
  does not make conditions bool-only.
- The user selected C-style implicit numeric conversions: numeric zero becomes
  false, nonzero becomes true, and bool converts to numeric 0/1. Comparisons and
  `and`/`or`/`not` return bool, with true/false literals. Integer conditions remain
  accepted. Numeric conversions apply to values, not array/function storage ABI.
- Map plain char storage to byte with target signedness recorded where numeric
  interpretation matters. Use libclang's target sizes/alignment for enums.
- Generate every public struct and typedef alias, including pointer aliases and
  opaque audio types. Preserve field order, padding, alignment, recursive pointer
  identity, and C names.
- Represent C inline arrays with packed inline storage, not managed Oby arrays.
  Support nested arrays and arrays of structs in both layout metadata and libffi.
  Verify offsets and aggregate ABI classification against compiled C probes.
- Add typed foreign-buffer views with explicit counts, read/write access, and
  owner/call lifetimes. Support element access and passing addresses for mesh,
  audio, shader, text, and file APIs without unchecked reference reinterpretation.
- Generate enum members, object-like numeric/string macros, colors, version
  constants, and documented aliases. Do not mistake function-like preprocessor
  implementation macros for exported functions. Retain existing Raylib names.

### C function pointers and callbacks

- Distinguish an Oby callable from a typed C function-pointer value. Approved
  forms: `cfunc<Fn>` for an ABI pointer and `Callback<Fn>` for an owning callback
  registration/trampoline. Neither reinterprets an Oby closure pointer as C code.
- Use libffi closures with explicit executable allocation failure handling.
  `Callback<Fn>.pointer()` exposes a borrowed typed pointer; the registration
  retains callable code, captured state, ABI descriptors, and host lifetime.
- Add a VM callable-entry interface for plain functions and closures. Same-thread
  callbacks support nested C-to-Oby-to-C calls using independent activation
  storage and saved execution state. Never restart top-level program execution.
- Stabilize all native-call argument/result storage before callback entry. Nested
  VM stack growth must not invalidate an in-flight ffi call or borrowed addresses.
- Foreign-thread callbacks attach explicit execution contexts. They cannot enter
  a VM already executing on another thread or access unprotected main-thread
  globals. Explicit ownership/lifetime checks apply to callback environments.
- Maintain stable pointer identity for registration and removal. Replacing or
  unregistering a callback prevents new entry and waits for active calls to finish
  before freeing its trampoline. Reject self-destruction from inside the callback;
  permit deferred disposal. Keep libraries loaded through final deregistration.
- C boundaries never propagate VM unwinds into C. Synchronous callback failures
  record an error and return an ABI-safe zero result, then fail the outer native
  call when C returns. Asynchronous failures enter a bounded runtime error queue
  for explicit polling and orderly shutdown. Prevent recursive error logging.

### C varargs and va_list

- Permit `...` as the final parameter of an `extern "C"` declaration. This is a
  separate construct from a typed Oby pack and does not declare an Oby variadic
  function body.
- Record fixed arity and concrete promoted argument types at each variadic call.
  Promote float to double and narrow integers/bool according to the target C ABI;
  reject managed objects, Strings without explicit C-string conversion, and
  unsupported aggregates in a C variadic tail.
- Use `ffi_prep_cif_var`; cache prepared signatures by full promoted type sequence,
  ABI, fixed count, and result. Include the same information in source declarations,
  fingerprints, serialized imports, and runtime validation.
- Keep actual C format semantics for `TraceLog` and `TextFormat`. Document static
  buffer lifetimes and require explicit copying when results must survive another
  call. Warn on verifiable literal-format mismatches; do not promise to validate
  arbitrary runtime format strings.
- Implement a generic target-specific `CVaList` borrow for x86-64 System V,
  including its array/struct calling convention and register/overflow areas.
  Copies and cleanup use va_copy/va_end semantics in generic runtime code.
  Raw byte copying or treating va_list as a universal pointer is insufficient.
- Supply a generic `CVarArgs::format(format, args)` operation that safely formats
  a copied list and returns an owned String. This allows TraceLogCallback to
  consume incoming arguments without raylib-specific glue. The borrowed list
  cannot escape the callback or cross threads.
- Other target ABIs require their own tested va_list implementation and must
  fail explicitly until supported.

## 6. Audio and raylib callback integration

- Bind all file-loader/saver callbacks, logging callbacks, stream callbacks, and
  stream/mixed processors. Ordinary rendering and window operations remain on
  the application's main thread; bindgen retains reviewed per-function affinity.
- Run direct audio callbacks in preattached, preallocated execution contexts on
  raylib's audio thread. Do not marshal a synchronous audio callback onto the main
  thread or wait for main-thread VM ownership.
- Introduce a verified real-time callback effect profile: bounded stack and work,
  no allocation/destruction requiring allocation or blocking waits,
  file I/O, formatting, logging, joins, or unsafe native calls. Reject unknown
  transitive effects and recursion without an established bound. Report callback
  budget overruns; do not claim hard real-time guarantees from an interpreter.
- Preallocate callback frames, aligned ffi scratch, error slots, and typed audio
  views. Support integer and float sample storage with stream format/channel
  counts; processor views use the pinned raylib processor format.
- A source callback failure fills its requested output with silence. A processor
  failure preserves the input where feasible; errors disable that registration
  and are reported later without allocating on the audio thread.
- Model raylib's internal audio-lock interactions. Never hold a user lock while
  entering an operation that can wait for an audio callback needing that lock.
  Reject blocking operations in the real-time profile and test lock inversion.
- Registration helpers retain the generic Callback handle while raylib holds its
  pointer. Detach/unregister and quiesce callbacks before unloading streams,
  closing audio, destroying shared state, or unloading libraries.
- Logging may originate on foreign threads or inside audio internals. Provide
  direct checked callbacks and a preallocated deferred logging option; copy
  messages before their C lifetime ends. General file callbacks may block only
  when their caller/thread contract allows it. Callback-returned allocations must
  use the allocator and release contract expected by raylib.

## 7. Generator, package, and FactionWars integration

- Pin the same 6.2 source commit already used by the demo:
  `02566453880e06bec97f5b8160fa6fe1e98397ca`. Reuse its verified archive hashes,
  license handling, WSL preparation, and incompatible-prebuilt source fallback.
- Extend bindgen deterministically for the required scalar/layout, alias,
  constant, function-pointer, and variadic constructs. Select all public header
  declarations rather than growing a handwritten allowlist.
- Keep reviewed ownership, retained-pointer, callback, buffer-length, allocator,
  main-thread, and real-time contracts in author metadata. Generation cannot
  infer these facts from C signatures. Consumers need no JSON sidecars.
- Produce a coverage report: every preprocessed public function, type, enum,
  public constant, and alias is generated or explicitly classified. Unsupported
  public APIs fail the final completeness gate; do not silently skip them.
- Reconcile declarations against the pinned compiled library's exported symbols.
  Handle compile-time feature configurations explicitly, and report omitted
  library capabilities instead of claiming usable APIs from declarations alone.
- Keep `Raylib::` names and the FactionWars import path stable. Separate generated
  declarations from maintained Oby helpers and preserve constructor call behavior
  without hand-editing regenerated output. Share preparation machinery with the
  existing demo; preserve its focused mode if useful.
- Update the game to use generated input/window constants and demonstrate actual
  threaded work. Keep game behavior changes minimal and distinguish pre-existing
  game issues from binding regressions.
- Ship the library and upstream license. Consumers require Oby and the prepared
  package, not libclang, a C compiler, or adapter binaries. Generic FFI support
  remains compiled into the development tool and standalone runner.
- Scope is raylib.h. raymath.h, rlgl.h, raygui, platform backends, and optional
  third-party extension APIs are separate packages, not hidden completeness gaps.

## 8. Implementation sequence and acceptance gates

1. **Baseline and inventory.** Freeze header/library inputs, capture the current
   game/demo behavior, enumerate public declarations and symbols, and write C ABI
   fixtures. Gate: every missing capability has an explicit inventory entry.
2. **Typed packs.** Implement syntax, inference, specialization, ownership modes,
   named aliases, diagnostics, formatting/source emission, and editor support.
   Gate: forwarding examples work for zero/mixed inputs and void/typed results.
3. **Runtime contexts and callback entry.** Remove mutable execution globals,
   establish safe nested callable invocation, program lifetime retention, and
   independent thread contexts. Gate: simultaneous VMs and nested native calls
   preserve state under sanitizers.
4. **Concurrency safety analysis.** Implement transferability, exclusive adoption,
   scoped borrows, callable/global effects, and reviewed native contracts.
   Gate: positive examples pass and alias/capture/escape counterexamples fail.
5. **General-purpose Thread API.** Implement typed spawn/join, transferred
   inputs/captures, typed owned results, recoverable outcomes and joining cleanup.
   Gate: independent jobs overlap on OS threads, return values, propagate errors
   and release resources without leaks or races. No extra concurrency APIs.
6. **Complete ordinary C ABI and generation.** Add scalars, arrays, aliases,
   constants, views, metadata, and coverage reports. Gate: all ordinary raylib
   signatures/layouts pass C-oracle tests and subsystem smoke tests.
7. **Callbacks and variadics.** Implement function pointers, closure lifetimes,
   reentrancy, foreign-thread entry, C promotions, and CVaList formatting.
   Gate: native C fixtures exercise every boundary independently of raylib.
8. **Audio and all raylib hooks.** Add real-time effect validation, preallocation,
   logging/file hooks, audio registration lifetimes and fault paths.
   Gate: direct audio callbacks work with deterministic sample
   fixtures and actual raylib audio integration.
9. **Package, game, and release validation.** Generate the full package, preserve
   imports/constructors, integrate FactionWars, update documentation, and validate
   source/raw-bytecode/relocated bundles. Gate: full inventory coverage, no
   unreported API exclusions, and all required tests pass.

Update this plan after each gate with evidence and discovered limitations. Never
label the package complete solely because compilation or a window demo succeeds.

## 9. Verification matrix

- **Packs:** zero/one/many heterogeneous inputs; named and inline workers; type
  aliases; explicit/inferred instantiation; trailing fixed arguments; ownership
  forwarding; void results; single evaluation; overload diagnostics; lexer range
  regressions; malformed/multiple packs; source-emission round trips; editor/LSP.
- **Ownership:** attempted use after transfer, hidden aliases, nested ref escapes,
  borrowed receivers, global access through helper calls, unknown native effects
  and transferred input/result cleanup after errors.
- **Threads:** prove OS-thread overlap without relying only on speedup; typed and
  void results; worker failures; join misuse; moved inputs/captures; result
  forwarding; unjoined cleanup; repeated startup/shutdown; partial allocation
  and OS launch/join failures.
- **C ABI:** C-derived sizeof/alignment/offsetof; bool normalization; narrow signed
  values and uint16 indices; aliases; nested inline arrays; mixed/large aggregate
  calls and returns; pointers-to-pointers; null/empty views; main-thread identity.
- **Callbacks:** same-thread and recursive native entry; foreign-thread overlap;
  closure capture ownership; signature mismatch; replacement; pointer identity;
  concurrent unregister; self-disposal rejection; callback error propagation;
  program and library lifetime; executable-closure allocation failure.
- **Varargs:** mixed integer/float/pointer promotions, zero and many tail values,
  literal format diagnostics, CString lifetimes, va_list copy/format/lifetime,
  both register and overflow arguments, malformed serialized descriptors.
- **Raylib:** window/input, 2D shapes/cameras, images/textures, fonts/text, shaders,
  3D meshes/materials/models/animation, collisions, files/compression/automation,
  audio/music/streams/processors, and VR configuration layout. Use deterministic
  CPU tests where possible and display/audio tests where hardware is required.
- **Audio:** exact sample-buffer fixtures; mono/stereo and integer/float formats;
  concurrent detach/close; callback failures;
  no allocations/blocking in the real-time path; callback budget measurements.
- **Distribution:** source, raw bytecode, and executable bundles from another
  directory without source/header/generator files. Verify retained callback and
  worker dependencies in the embedded runner and library deployment.
- **Regression:** full existing build/tests, frontend-only and VM-only archives,
  editor grammar corpus, ASan/UBSan/leak checks, and separate ThreadSanitizer
  builds for concurrency fixtures. Record third-party instrumentation exclusions;
  sanitizer success alone is not a proof of synchronization correctness.

Use bounded test waits and deterministic barriers. Missing display/audio hardware
must be reported as an integration test not run, never silently counted as a pass.
Avoid claiming fixed performance guarantees without measurements.

## 10. Examples and compatibility

### Named worker and typed result

```oby
double_number := (int number) -> int {
    return number * 2
}

worker := Thread::spawn(21, double_number)
answer := worker.join() // Thread<int> produces int: 42
```

Passing `double_number` passes a callable. `double_number(21)` calls it immediately
on the current thread. Inline function literals are optional, not part of what
makes threading or packs work.

### Named function type and worker

```oby
type Worker = (int) -> int
double_number := (int number) -> int { return number * 2 }

run := () {
    Worker operation = double_number
    worker := Thread::spawn(21, operation)
    answer := worker.join()
}
run()
```

### Named type for a reusable parameter-pack wrapper

```oby
type Operation<R, Args...> = (Args...) -> R

run_logged := <R, Args...>(
    String label,
    Args... inputs,
    Operation<R, Args...> operation
) -> R {
    print("Starting: ${label}\n")
    result := operation(inputs...)
    print("Finished: ${label}\n")
    return result
}

calculate_damage := (int strength, float multiplier) -> int {
    return int(float(strength) * multiplier)
}

damage := run_logged("Calculate damage", 20, 1.5f, calculate_damage)
```

This example has a non-void result. A wrapper accepting void operations must use
the language's void-return forwarding rule rather than declare a void local.
Implement `return operation(inputs...)` for both void and non-void specialization;
do not silently introduce general void variables.

### Compatibility and explicit limits

- Keep existing single-threaded ref semantics and both function-alias spellings.
  New checked boundaries may reject existing functions when used as workers or
  callbacks; diagnostics must explain the captured/global/borrowed dependency.
- These examples are proposed APIs, not runnable claims about the current tree.
- Introduce a new image format version when callable, variadic, scalar, or thread
  metadata changes serialization. Reject incompatible images clearly; rebuild
  the embedded runner and bundles together. Never serialize OS handles, stacks,
  or live callback trampolines.
- Linux x86-64 ABI support, graphics/audio affinity, C ownership,
  raw-pointer safety limits and interpreter audio timing remain
  explicit constraints even after API coverage is complete.
- Broader reference lifetime checking is a possible future use of the analysis,
  not a prerequisite or an implicit commitment to redesign all references now.

## References

- Existing plans: `source_native_bindings.md`, `c_library_bindings.md`,
  `libffi.md`, and `large_structs.md`.
- Repository contracts: `docs/native-packages.md`, `docs/backends.md`,
  `docs/memory.md`, and `docs/grammar.md`.
- Authoritative raylib input: the pinned commit's `src/raylib.h`, `src/raudio.c`,
  and export table; do not substitute a moving online cheatsheet for that ABI.
- [Pinned raylib source](https://github.com/raysan5/raylib/tree/02566453880e06bec97f5b8160fa6fe1e98397ca).
- [libffi closure implementation](https://github.com/libffi/libffi/blob/master/src/closures.c)
  and [call-interface preparation](https://github.com/libffi/libffi/blob/master/src/prep_cif.c).

# Complete raylib bindings, typed parameter packs, and general-purpose threading

Status: implementation in progress; inventory, typed parameter packs, and the
runtime-context/callable-entry foundation, compiler concurrency summaries, and
scoped helper/capture proofs, isolated host entry, owned tasks and initial
language Thread spawn/join, recoverable outcomes and the initial checked Shared
adoption/clone/scoped-callback profile, sorted multi-lock entry, integer atomics
and bounded ownership-transferring channels with cancellation-aware waits are
implemented.

Implementation started after checkpoint commit `4e35a25`. API inventory work is
in `d7e7c91`; typed parameter packs are implemented as described below. Further threading,
additional C ABI support, and full raylib generation remain pending.

### Progress: bounded channels and cancellation-aware waits (step 5, partial gate)

- Added `Channel<T>(capacity)` with owning `clone`, idempotent `close`, blocking
  `send`/`receive` and nonblocking `try_send`/`try_receive`. Structured results
  distinguish successful null payloads from closed/cancelled/full/empty. Receive
  `value()` and failed-send `unsent()` transfer their payload exactly once.
- Successful sends publish owned graphs into a bounded FIFO. Unsuccessful
  closed/cancelled/full sends place the unsent graph in the result for recovery
  or cleanup. Infrastructure failures preserve the source owner. Closure wakes
  waiters and drains queued values; final control release destroys leftovers.
- General cancellation registrations and internal persistent wake events avoid
  lost notifications and serialize cancellation with waiter removal. Channel
  blocking operations accept ordinary explicit tokens; cancellation wakes both
  blocked producers and consumers. No Thread-specific token API was added.
- General ownership proofs now permit a fresh local created and transferred in
  the same branch/loop body. Facts expire on control-region exit; outer owners,
  reassigned outer bindings, for-initializer owners and outstanding aliases stay
  rejected. Chained resolved method calls check their receiver once, matching
  bytecode evaluation rather than erroneously consuming a moved argument twice.
- Image format **32** adds Channel kinds/opcodes. Full suite: **392 passed,
  0 failed**. Source, saved images, standalone runner, bundles and emitted source
  agree; separate frontend and VM archives build. Tests include producer/consumer
  backpressure, FIFO/draining, cancellation/close wakeups, null and owned messages,
  recovery/retransfer, one-shot extraction, frontend/artifact disposal and
  allocation, mutex/condition initialization and wait failures.
  ASan/UBSan with leak detection and TSan pass the new Channel/cancellation-wait
  tests and the prior concurrency/runtime regression set.
- Step 5 remains incomplete: general Mutex/ConditionVariable, managed scoped
  callback captures, broader graph mutation/native contracts and automatic
  Thread-owner cancellation/teardown still need implementation. Thread cleanup
  currently joins. Full C ABI, callbacks/variadics, audio and raylib generation
  remain subsequent gates; channels do not mark raylib coverage complete.

### Progress: explicit cooperative cancellation flags

- Added the plan's explicit `CancellationSource()`/`CancellationToken` values.
  Source `cancel()` sets one shared stop flag; `token()` creates a read-only
  observer; both support owning `clone()` and `is_cancelled()` queries. Workers
  receive tokens through ordinary arguments or moved captures. Cancellation is
  explicit and monotonic; no separate thread-specific token API or changed spawn
  signature was adopted.
- Requests and queries allocate no heap memory and use sequentially consistent
  atomic access. Tokens retain their state/artifact independently of source
  wrappers. Requests are idempotent; observing a stop does not throw or terminate
  an OS thread. Callers explicitly request cancellation before joining workers
  that need it.
- General opaque-resource contracts now also cover non-generic source/token
  definitions. Owned graph leaves, immutable callable/effect facts, scoped
  helpers, moved captures, results and Shared storage use the existing general
  ownership machinery. Forged construction, inheritance and token-side requests
  are rejected.
- Image format **31** adds cancellation kinds/opcodes. Source, saved images,
  standalone runner, bundles and source-emission round trips agree. Frontend and
  VM archives build independently. Full suite: **387 passed, 0 failed**.
  ASan/UBSan with leak detection and TSan pass cancellation and prior concurrency/
  runtime regressions, including six concurrent readers, memory publication,
  allocation failures, source/token authority and retained ownership/artifacts.
- This is the explicit CPU-work profile. Cancellation-aware blocking waits,
  automatic Thread-owner cancellation/teardown, Mutex/ConditionVariable and
  channels remain pending in step 5. Thread cleanup still joins; no implicit
  cancellation behavior is claimed. Structural graph mutation and managed
  scoped-callback captures remain conservative. Later C ABI, callback/varargs,
  audio and final raylib/FactionWars gates remain pending.

### Progress: sequentially consistent integer atomics

- Added `Atomic<T>(value)`, `clone`, `load`, `store`, `exchange`, `fetch_add`,
  `fetch_sub` and strong `compare_exchange`. T is an integer/byte scalar; every
  operation uses sequential consistency. Arithmetic wraps to the stored width.
  Value operations allocate no heap memory.
- Agreed compare-exchange result with the user: return previous T; equality with
  expected means success. Expected/desired are values, with no hidden reference
  mutation, spurious failures or result sentinels. Exchange and arithmetic RMW
  operations also return previous T; store returns void.
- Distinct owning wrappers share an atomic control block and pin their artifact.
  Source and runtime graph proofs admit these handles as protected leaves.
  Worker parameters, moved closure captures, owned results/outcomes and Shared
  storage work without blanket object reference counting or native exceptions.
  Immutable prelude methods have checked lifetime/effect contracts; unrelated
  factories, mutable methods and ordinary borrowed graphs stay conservative.
- Image format **30** adds the Atomic resource/opcodes. The loader rejects invalid
  operation/width encodings, and runtime checks handle/artifact/layout and block
  bounds. Source, saved images, standalone runner, bundles and source-emission
  round trips agree. Frontend and VM archives build independently.
- Full suite: **384 passed, 0 failed**. ASan/UBSan with leak detection and TSan pass
  atomic and prior concurrency/runtime regressions. Tests cover six-way unique
  RMW/CAS tickets, cross-thread memory publication, byte/64-bit wraparound, failed
  and successful CAS, allocation failures, handle/artifact retention and language
  worker/owned-capture/result/protected-storage integration.
- Remaining step 5 work includes synchronization APIs, channels, cancellation
  and cancellation-aware teardown. Cancellation remains the planned explicit
  source/token model; no separate thread-specific token API has been adopted.
  Structural graph mutation and managed scoped callback captures remain open.
  Later C ABI, callback/varargs, audio and final raylib/FactionWars gates remain
  pending.

### Progress: sorted Shared multi-lock callbacks

- Agreed public syntax: `Shared::with_locks(handles..., operation)`. It accepts
  heterogeneous Shared types and a named or inline callback with one `ref<T>` per
  handle, returns R with escape checks, and preserves callback argument order.
  Handles evaluate left to right, then the callback. Existing value packs expand
  into the call without new pack syntax.
- Distinct control blocks are retained and locked in a stable order. Repeated
  handles and clones sharing a control lock that mutex once and pass ordinary
  aliases. Reverse argument orders across workers cannot invert the lock order.
- Added grouped scoped-borrow proofs and private callable entry. Helpers can use
  all protected parameters together; escapes from any parameter and unrelated
  references remain rejected. Single-parameter and ordinary summaries retain
  their meanings. Image format **29** records group facts; older images require
  recompilation.
- Normal returns, callback errors, staging failures, mismatched layouts and
  partial mutex acquisition release every acquired lock. Writes before callback
  errors remain visible; lock scope does not promise rollback.
- Full suite: **381 passed, 0 failed**. ASan/UBSan with leak detection and TSan
  pass the multi-lock and existing concurrency/runtime failure regressions.
  Six-way reversed-order contention, duplicate controls, error unwind, allocation
  and partial acquisition failures are covered. Source, saved images, standalone
  runner and bundles agree; frontend and VM archives build independently.
- Step 5 still needs remaining synchronization APIs, atomics, channels,
  cancellation and deterministic cancellation-aware teardown. Structural graph
  mutation and managed callback captures remain conservative. Later C ABI,
  callbacks/variadics, audio and final raylib/FactionWars gates remain pending.

### Progress: Shared ownership and scoped callback results

- Confirmed with the user that `with_lock(operation)` returns R. Independent
  scalar/owned results are allowed; protected aliases must not escape.
- Added `Shared<T>(move value)`, explicit owning `clone()` wrappers and
  `with_lock` backed by atomic control refs and a pthread mutex. Plain assignment
  keeps ordinary alias semantics. Final release destroys protected storage using
  the retained artifact/schema. Existing protected handles are owned graph leaves.
- Adoption uses the existing general source transfer proof and runtime owned
  graph validator. Allocation/mutex failures leave source owners intact. Distinct
  clone wrappers can move into workers; duplicate wrapper ownership is rejected.
- Added strict scoped loan summaries, distinct from ordinary non-retaining
  parameter summaries. Scalar/field copies and independent owned String/array
  results work. Returning a protected projection, hiding it in a result graph,
  retaining it, or using unrelated references through helpers is rejected.
- Added a private scoped callable entry that validates the concrete borrow ABI
  and preserves VM isolation. Callback errors unwind before unlocking. Worker
  admission supports verified scoped callback/helper dependencies. Blocking
  synchronization has a separate transitive effect and cannot hide inside a
  single-lock callback helper. Source and runtime guards reject nested locks.
- Image format **28** records strict loan facts and referent size/shape/drop/
  representation. Old artifacts require recompilation. Source, compiler image
  entry, standalone runner and bundled Shared examples agree. Separate frontend
  and VM archives build. Full suite: **379 passed, 0 failed**.
- Focused ASan/UBSan with leak detection and TSan pass for Shared host/language
  worker execution, six-way contention, independent results, callback failure
  unlocks, nested owner/artifact retention and allocation/mutex recovery. The
  broader threading, handoff, parameter/effect, runtime/I/O and image failure
  regressions pass both sanitizer modes as well.
- Current limits remain explicit: reads and inline field/element writes; inline
  callback captures; direct checked adoption; conservative arbitrary factories.
  Structural graph mutation, protected-handle callback captures and the remaining
  synchronization/cancellation APIs are still step 5 work. Sorted multi-lock
  entry was added in the follow-up milestone above.
  No later plan gate, full raylib generator or FactionWars completion is claimed.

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
  Language Thread/Shared APIs, checked concurrency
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
  language Thread/Shared APIs remain pending.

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
  Thread/Shared, C callbacks/varargs, and full raylib generation remain pending.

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
  scoped-borrow escape proofs remain mandatory before exposing Thread/Shared.
- Guide: `docs/concurrency-analysis.md`. Next: integrate checked transfer/borrow
  proofs, artifact/runtime contract validation, immutable worker dependencies,
  and the pthread-backed language APIs. Thread/Shared remain pending.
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
  does not emit a runtime transfer or expose Thread/Shared APIs.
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
- Thread/Shared APIs remain pending. Next: artifact-owned contract metadata,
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
  contracts, Thread/Shared and the language spawn/join API remain pending. Next:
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
  entry. Cancellation, entry rejection and execution failure clean up the correct
  owners. Moved captures extracted into results are not destroyed twice.
- Successful result handles pin artifact/schema storage independently of task,
  frontend and wrapper lifetimes. Task execution/result take are one-shot and
  active tasks reject close. OS thread publication still requires host coordination.
- Native/raw-reference effects, borrowed/unknown/callable value shapes and
  unverified helper captures remain blocked. Next: connect source proofs to
  emitted owner disarming, pthread launch/failure handling and result adoption
  for language Thread spawn/join. Shared and native lifetime contracts remain pending.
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
  contracts, Shared, synchronization, channels and cancellation remain pending.
- Validation: **374 passed, 0 failed**. Focused ASan/UBSan with leak detection
  and TSan pass language/runtime tests, allocation/launch failure injection and
  the runtime foundation suite. Independent frontend/VM archives build. The
  thread example agrees under source execution, image execution, `oby-run` and
  the bundled runner. Runtime tests synchronize two pthread starts, exercise
  owned and void results, error traces, repeat joins and unjoined cleanup.

### Progress: recoverable thread outcomes (step 5, partial gate)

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
- Step 5 remains incomplete. Next: Shared adoption, explicit clone and scoped
  lock borrows; then the remaining synchronization/atomic/channel/cancellation
  interfaces and the standalone producer/consumer acceptance application.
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
  `build/parameter-packs-*`. This phase adds no Thread/Shared APIs, C varargs,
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

The current FactionWars package contains 28 functions, three structs, a Linux
shared library, and custom Color/Rectangle constructors. The cached 6.2 header
contains 619 `RLAPI` declarations; establish the authoritative preprocessed count
and actual exported-symbol inventory before treating that number as a coverage
target. The existing raylib demo deliberately generates a small subset.

Existing foundations:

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
- Support synchronized shared Oby objects. Ordinary unrestricted shared mutable
  memory is not the selected model.
- Each thread has independent execution state. Mutable globals are not silently
  copied or shared; worker access requires explicit shared handles.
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

## 4. Threading, synchronization, and ownership

### Public API defaults

The following names establish the intended interfaces. Implement them as ordinary
prelude APIs backed by runtime facilities, with compiler-recognized ownership and
access contracts where necessary.

| Interface | Contract |
| --- | --- |
| `Thread::spawn(inputs..., worker)` | Starts a joinable OS thread and transfers its argument storage and owned callable environment. |
| `Thread<T>.join()` | Joins once and returns T; reports worker failure through the existing VM error path. |
| `Thread<T>.join_result()` | Joins once and returns a recoverable `ThreadOutcome<T>` with success/failure status and error text. |
| `Shared<T>(value)` | Transfers exclusively owned data into protected shared storage. |
| `Shared<T>.clone()` | Produces a new owning handle to the same storage. |
| `Shared<T>.with_lock(operation)` | Grants a scoped mutable borrow, returns the callback's R with escape checks, and unlocks on return or VM error. |
| `Shared::with_locks(handles..., operation)` | Locks distinct controls in stable order, passes refs in argument order (including aliases), returns R with escape checks, and unlocks on return or VM error. |
| `Mutex`, `ConditionVariable` | Provide scoped locking and predicate-based waiting for synchronization beyond a single Shared value. |
| `Atomic<T>` | Supports integer/byte scalar load, store, exchange, compare-exchange, and integer fetch-add/subtract. |
| `Channel<T>(capacity)` | Creates a bounded ownership-transferring queue; capacity must be positive. |
| Channel send/receive | Blocking operations, nonblocking try variants, close, and recoverable closed/cancelled statuses. |
| `CancellationSource`, `CancellationToken` | Cloneable cooperative cancellation state; cancellation-aware waits wake promptly. |

Use structured result types for recoverable joins and channel operations. Value
extraction requires success; do not encode failure as a null T or an ambiguous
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
- Spawn accepts inline transferable values, exclusively owned object graphs,
  immutable program data, and explicit thread-safe handles. Reject borrowed stack
  references, unprotected mutable heap captures, and unknown transfer effects.
- Use atomic reference counts on shared control blocks, channels, cancellation
  state, and thread handles. Do not add blanket reference counting to all Oby
  objects or change ordinary alias cleanup semantics.
- Ordinary assignment remains an alias under existing rules; `.clone()` creates
  another owning shared handle. Shared constructors and ownership transfers must
  reject values with outstanding or unproven aliases.
- Lock borrows cannot escape through returns, fields, globals, nested containers,
  retained callbacks, or unverified native calls. Track nested projections and
  effects across helper functions. Use conservative rejection for unproved cases.
- Existing raw refs remain programmer-managed outside checked boundaries.
  Arbitrary foreign C code cannot be proved safe: checked threading APIs accept
  native calls only with reviewed thread, borrowing, retention, and lifetime
  contracts. Raw FFI is explicitly outside that guarantee.
- Shared storage cannot contain arbitrary external borrowed references. Admit
  owned graphs, protected handles, and explicitly managed foreign-buffer owners
  with verified lifetime contracts. Reject untracked cross-thread pointers.
- A scoped lock uses a nonrecursive mutex. Diagnose statically visible recursive
  acquisition and use debug owner checks. Support acquiring multiple Shared
  values in a stable control-block order through a dedicated multi-lock helper.
  Condition-variable waits release and reacquire their associated mutex and
  always recheck a predicate.
- Default atomic operations use sequential consistency. Initial API exposes no
  weaker memory-order knobs. Atomics are not a substitute for protecting an
  object's compound invariants.
- Cancellation is cooperative. Never terminate an OS thread asynchronously.
  Users must check tokens during CPU work; blocking thread APIs accept tokens.
- No detached threads initially. An unjoined handle requests cancellation and
  joins at cleanup; document that noncooperative workers can delay shutdown.
  Reject self-join and repeated joins. Never implicitly join while holding a
  lock needed by that worker; diagnose visible cases and report the restriction.
- Worker errors unwind worker-owned values and locks. They do not unwind another
  thread's stack. Queue closure wakes waiters; pending messages are destroyed
  exactly once when no receiver can consume them.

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
  16-bit mesh indices and one-byte C bool parameters/fields. Implementation
  default: `uint16`, `int16`, and `int8` numeric types plus a distinct `cbool`
  scalar. `byte` remains unsigned 8-bit. This avoids silently assigning C bool
  normalization semantics to every byte.
- `cbool(value)` canonicalizes truth to 0/1; C bool loads/results normalize;
  stores and arguments use the true one-byte ABI. Preserve truth tests and
  existing game calls, providing compatibility wrappers where a byte result
  signature must remain usable. This is not a general language bool redesign.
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

- Distinguish an Oby callable from a typed C function-pointer value. Proposed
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
  globals. Transfer/shared-state checks apply to callback environments.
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
  Promote float to double and narrow integers/cbool according to the target C ABI;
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
  no allocation/destruction requiring allocation, blocking locks, channel waits,
  file I/O, formatting, logging, joins, or unsafe native calls. Reject unknown
  transitive effects and recursion without an established bound. Report callback
  budget overruns; do not claim hard real-time guarantees from an interpreter.
- Preallocate callback frames, aligned ffi scratch, error slots, and typed audio
  views. Support integer and float sample storage with stream format/channel
  counts; processor views use the pinned raylib processor format.
- Supply reusable fixed-capacity SPSC buffers for worker-generated audio/control
  data. Producers and consumers have explicit ownership. Underflow supplies
  silence; overflow reports a counter and never blocks the audio thread.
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
5. **General-purpose threads.** Implement typed spawn/join, shared handles,
   synchronization, atomics, channels, cancellation, recoverable outcomes, and
   deterministic teardown. Gate: a non-raylib producer/consumer application runs
   concurrently, propagates failures, and shuts down without leaks or races.
6. **Complete ordinary C ABI and generation.** Add scalars, arrays, aliases,
   constants, views, metadata, and coverage reports. Gate: all ordinary raylib
   signatures/layouts pass C-oracle tests and subsystem smoke tests.
7. **Callbacks and variadics.** Implement function pointers, closure lifetimes,
   reentrancy, foreign-thread entry, C promotions, and CVaList formatting.
   Gate: native C fixtures exercise every boundary independently of raylib.
8. **Audio and all raylib hooks.** Add real-time effect validation, preallocation,
   SPSC buffers, logging/file hooks, audio registration lifetimes, and fault paths.
   Gate: direct audio and buffered generation work with deterministic sample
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
  borrowed receivers, global access through helper calls, unknown native effects,
  Shared adoption failures, safe cloned handles, guard cleanup after errors.
- **Threads:** prove OS-thread overlap without relying only on speedup; typed and
  void results; worker failures; join misuse; cancellation during waits; channel
  backpressure/closure; condition-variable predicates; atomic increments; shared
  lifetime stress; repeated startup/shutdown; partial allocation failures.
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
  SPSC wraparound/underflow/overflow; concurrent detach/close; callback failures;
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

### Shared state with a named function type and worker

```oby
Counter := type {
    value := 0
}

type CounterAccess = (ref<Counter>) -> void

increment := (ref<Counter> item) {
    item.value += 1
}

count_work := (Shared<Counter> state) -> int {
    for i := 0; i < 1000; i += 1 {
        state.with_lock(increment)
    }
    return 1000
}

counter := Shared<Counter>(Counter())
worker := Thread::spawn(counter.clone(), count_work)
counter.with_lock(increment)
completed := worker.join()
```

The final protected count is 1001. Access to it still requires with_lock. A copied
Shared handle points to the same data; it does not duplicate Counter. The worker
owns its transferred handle for its execution lifetime.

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
  live callback trampolines, or runtime Shared identities.
- Linux x86-64 ABI support, graphics/audio affinity, C ownership, cooperative
  cancellation, raw-pointer safety limits, and interpreter audio timing remain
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

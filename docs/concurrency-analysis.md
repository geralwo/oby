# Compiler metadata for concurrency boundaries

The compiler computes conservative capabilities for concrete functions after
type and ownership checking. This supplies the behavior analysis needed by
future Thread/Shared and callback boundaries. It does not expose a language
threading API or change ordinary single-threaded
reference rules.

## Function effects

`compiler/concurrency.h` exposes `concurrency_analyze`,
`concurrency_callable_effects`, and `concurrency_require_callable`. Concrete
function AST nodes carry a checked marker, transitive effect bits, and a source
witness. Queries also require the owning Sema's current successful analysis
generation; failed reruns invalidate old proofs. A zero bitmask is meaningful
only when marked checked. Unknown or
dynamic callable expressions report an unknown effect.

The analysis records mutable global reads/writes, unreviewed native calls,
unverified indirect/instance-method calls, borrowed captures, moved captures
needing ownership proof, reference memory, main-thread affinity, and unknown
effects. Stable named functions and aliases form call-graph edges. Effects
propagate to a fixed point, including recursive cycles and generic/typed-pack
specializations. Reassignment and address exposure prevent stable target proof.
Constructing a nested function does not execute its body; that function receives
its own summary and capture requirements.

Body effects and direct capture requirements are also recorded separately.
`concurrency_callable_body_effects` includes the full requirements of called
helpers: proving a worker's own environment does not discharge another
function's captured dependencies. Native-call reachability is preserved even
when a host review supplies a zero behavior mask.

Ordinary code may have any of these effects. Only an explicit checked consumer
calls `concurrency_require_callable`; rejection reports the capability and, when
available, the originating source location. Typed function parameters, dynamic
method dispatch, conditional/factory-produced callables, object construction and
default-field effects remain conservative until more precise proofs exist.
Reference use currently requires review even when a local borrow could eventually
be shown safe. This rejects unproven cases rather than guessing.

## Native reviews

Native declarations default to unreviewed. Trusted embedding/compiler integration
can rerun analysis with `ConcurrencyNativeContract` entries matching the exact
name, signature, borrowing/owned-result flags, and ABI hash. A missing, changed,
or malformed contract remains unreviewed. A reviewed call can still carry a
main-thread restriction or other effects. ABI layout and argument borrowing alone
do not establish thread safety, retention behavior, or device affinity.

Native review declarations are compiler metadata only at this stage. They are
not matched against native implementations at worker entry. Format 24 preserves
native-call reachability independently of the effect mask, so even a zero-effect
review cannot admit a native call to the initial worker API. Language workers
with native calls still need exact implementation/lifetime/affinity contracts
validated by the runtime. Ordinary `vm_call` remains a general host callback API.

## Value transfer requirements

`concurrency_transfer_requirements(type)` describes the entire type shape:
inline values, owned managed storage, callable values, borrowed references, and
unknown/dynamic storage. Flags combine through arrays, inline structs, object
fields, inheritance, and recursive nominal graphs. Callable-valued fields still
need environment/effect review. Raw/managed references remain borrowed even when
hidden inside aggregates; erased `object` storage remains unknown.

This query does not prove that a value graph is exclusively owned. In particular,
the existing binding ownership checker does not track outstanding aliases.
The scoped transfer checker below proves a conservative subset at explicit
boundaries. Thread spawn and Shared construction still need to connect these
proofs to runtime handoff and worker/capture contracts. Marking a capture `move`
records a requirement for proof; it does not waive it.

## Scoped ownership handoffs

`concurrency_require_transfers(sema, region, values, count)` checks proposed
handoffs in a concrete function or program. Each `ConcurrencyTransfer` names an
existing AST expression and the concrete storage type after ordinary argument
conversion. The expected type matters: copying a scalar read through a reference
is different from storing that reference in a worker. Ordinary typechecking must
have established the conversion before this API runs.

The checker tracks allocation roots, owning/moved capabilities, local aliases,
and projected loans. It accepts a limited set of fresh arrays, nested fresh
graphs, plain data objects, String copies/interpolations, and inline values.
Loans follow concrete parameter, element, and field storage types, including
implicit reference conversions; scalar storage copies do not retain their lender.
Scoped aliases retire when their lexical block ends; writing through a reference
keeps its loan live. Direct local moves carry the same root into the destination.
Field/buffer projections retain their lender identity and cannot acquire owning
capabilities merely because the lender's binding leaves scope.

At a handoff, the checker rejects live aliases and unproven construction or
escape histories. After it, parent reads, writes, captures and old moved-binding
uses are rejected. Explicitly replacing the binding with independent fresh data
is allowed. Several handoffs can be checked together in evaluation order.
Immutable program String constants can remain shared; the eventual runtime
consumer must retain the owning artifact for their full lifetime.

Current proof limits are intentional: runtime-dependent branches/loops involving
heap transfers, arbitrary helper/constructor results, unverified retaining calls,
container escapes, ownership extraction from projections, manual owners,
erased values, callable-valued aggregates and owning parameters with unproved caller
preconditions are rejected. Literal `if 0`/`if 1` can establish ordinary lexical
scopes without a branch merge. Object defaults and String construction use a
restricted expression set: helpers can otherwise expose a partially constructed
receiver or one of its children. The checker does not infer a borrow contract
from an owning function parameter or a zero effect bitmask.

This operation is opt-in and does not change ordinary reference behavior. It
does not rewrite the AST, emit transfers or start a thread. Callable transfers
also check the body and environment described below. The consuming boundary
must preserve evaluation order, implement each
proved handoff exactly once, retain artifacts, and separately validate callable
behavior/captures and runtime contracts. A consuming boundary must not return an
unprotected alias to a transferred input. These proof requests are trusted
compiler integration points, not user annotations that make arbitrary helpers
into transfer endpoints. Failed/partial proofs return an error
and release their analysis state; allocation failures cannot leave cached approval.

## Scoped helper contracts

`concurrency_parameter_effects` reports reads, inline writes, graph writes,
retention, returned aliases, consumption, and unknown behavior for one concrete
parameter. `concurrency_parameter_is_scoped` accepts only reads and inline
writes. The transfer checker permits these verified helpers before handoff:

```oby
length := (int[] values) -> int { return values.length }
edit := (int[] values) { values[0] = 42 }
```

Managed/reference arguments follow their lender through local aliases,
projections, helper results and implicit conversions. Scalar argument/result
copies carry no loan. Summaries propagate through stable helper calls and use
a monotone alias union to include loop-back retention. Move parameters consume
their storage. Native/dynamic calls, recursive loan-proof cycles, unknown
declarations, graph mutations and captured/stored loans cannot establish a
scoped contract. These facts are inferred; an effect-free body alone does not
prove that a parameter cannot escape. Results are cached per analysis generation;
failed allocations produce unknown facts rather than approval.

## Callable environment handoffs

Direct function values can cross a proposed boundary when their body has no
unverified effects and their environment graph passes the ownership proof.
Capture-free code and inline captures are independent; immutable program
constants require retained artifact lifetime. Managed captures must be explicitly
moved from proven local owners. The checker records environment-to-capture edges
and verifies the whole graph at publication, including outstanding parent loans.
A temporary loan may end before publication. Borrowed heap captures, reference
captures and nested callable captures remain unproved. Parent use of a captured
graph after publication is rejected, including use through an old moved binding.

For example, the environment of `() [move values] -> int { return values.length }`
can be proved when `values` is a fresh local array with no live aliases. A closure
that captures the array without `move`, or calls an unverified captured helper,
cannot pass. Calling a closure before publication remains conservative because
its environment may escape. Native calls still require parameter lifetime
contracts and runtime validation, even after a zero-effect host review. Borrowed,
unknown and callable results require additional return proofs. Ordinary owning
return rules still apply to managed results.

## Artifact contracts and isolated worker entry

Image format **27** owns copies of concrete function effects, separate body and
capture requirements, native-call reachability, parameter offsets/sizes, move
modes, transfer shapes, destruction indices and inferred loan summaries. Capture
records preserve their transfer shapes, move modes and destruction indices.
Stable, capture-free global function
dependencies carry slot offsets and artifact function references. Loading
validates flag masks, concrete parameter layouts and dependency references;
older images require recompilation. Native reviews, live values and successful
source ownership handoffs are not serialized as permission to transfer data.

`vm_prepare_worker(vm, program, worker, error)` prepares an unused VM for one
capture-free function with inline arguments/results. It validates checked
contracts over the dependency graph, includes function constants conservatively,
rejects native calls and mutable/undeclared global access, and seeds only
immutable function dependencies. Recursive function graphs and stable aliases
work without running top-level code. It does not resolve unrelated native imports.
Failed admission releases temporary state and leaves VM program/globals unchanged;
successful preparation retains the artifact independently of frontend/image
wrappers. Host resources still obey ordinary host lifecycle rules.

`vm_call_worker` invokes that selected worker using the concrete Oby byte layout.
It shares ordinary VM admission, errors, stack reservation and unwind behavior.
Worker VMs reject `vm_run`, ordinary `vm_prepare` and ordinary `vm_call`; a normal
VM cannot enter through `vm_call_worker`. Separate prepared worker VMs can run on
different host pthreads, and an idle worker VM may migrate with host coordination.
The immutable artifact and its contract tables may be read concurrently.

This entry API remains restricted to inline inputs/results. The owned task API
below supplies a separate one-shot handoff. Internal worker code may allocate
private values under ordinary cleanup rules. Contract validation trusts
compiler-produced artifacts; it does not make arbitrary bytecode memory accesses safe.

## Owned worker tasks

`vm/worker.h` provides a trusted compiler/host transaction. A compiler integration
must first run the scoped source transfer proof. A host must supply correctly
typed, exclusively owned graphs with no external aliases; the runtime cannot
discover arbitrary aliases in the parent. There is no Oby annotation or public
language spawn endpoint that waives these conditions.
The stored type must preserve the concrete destructor: a borrowed base-class
view cannot replace a derived owner. The source transfer proof rejects that
erasure even when the worker parameter itself is non-owning.

`vm_worker_task_create(program, &callable, input_slots, count, error)` validates
the worker body/dependencies, stages raw parameter bytes and a result buffer,
pins the artifact, and validates the input/environment graphs. Each slot points
to the concrete Oby value, including unaligned byte layouts. Supported managed
values occupy one pointer and have concrete destruction metadata. Borrowed,
erased and nested callable shapes remain rejected. Graph checks reject duplicate
or overlapping mutable allocations, cycles, arena/scratch storage and borrowed
buffer views. Immutable String constants must belong to the retained artifact.
Managed captures require explicit moves, except pinned immutable constants;
inline captures are copied within the consumed environment. Transitive helper
capture requirements remain body effects and cannot be discharged by proving
only the root environment.

All fallible staging finishes before commit. Failure leaves every source slot
unchanged. Success clears managed input slots and the closure owner slot;
immutable Function code and inline values are copied. The task then owns all
committed values. Publish the task pointer with normal host synchronization
(for example, `pthread_create`), and coordinate its pointer lifetime. This API
does not launch a thread or make OS thread creation part of the transaction.

`vm_worker_task_run` admits exactly one execution. Before VM entry the task owns
every input; after accepted entry, move-mode parameters belong to the VM's
ordinary cleanup/unwind machinery. The task retains borrowed-mode parameters
for the call and destroys them afterwards. Moved closure fields are cleaned up
from their current slots, so captures extracted into an owned return are not
destroyed twice. Entry rejection, cancellation before running and execution
errors release the appropriate owners. `vm_worker_task_close` rejects active
execution; closing a ready task cancels its committed work and destroys inputs.

A successful run exposes a `VMWorkerResult` through
`vm_worker_task_take_result` exactly once. `vm_worker_result_data` borrows the
concrete result bytes; `vm_worker_result_release` destroys an owned value and
releases its retained artifact. The result remains valid after the task,
frontend, program/image wrapper and other VMs are disposed. Leaving a result
untaken makes task close destroy it. Ordinary compiler return ownership rules
apply; native/raw-reference effects remain rejected.

The initial language `Thread::spawn`/join endpoint connects source proofs to
emitted owner disarming, pthread launch/failure handling and result adoption.
Every concrete spawn region is checked after ownership/effect analysis. Guarded
argument slots own evaluated inputs until task commit; launch/entry failures
unwind the appropriate owners. Thread handles use a resource finalizer and an
atomic control-block reference shared with the executing pthread. Source spawn
is recognized only on the trusted prelude Thread template; the join entry
primitive is private to the prelude. Constructors and subclasses cannot forge handles.
See [threads](threading.md) for the public API and current limits.

Recoverable `join_result()` outcomes now retain the successful result/artifact
or copied worker error and trace independently of the Thread handle. Status/text
queries are non-consuming; value extraction validates success and matching
artifact/layout and admits one transfer under a mutex. Void and null successes
remain distinct from failures. Constructors/subclasses cannot forge outcome
resources, and outcomes remain unverified across worker boundaries. Infrastructure
allocation/OS failures still propagate rather than being encoded as worker outcomes.

Direct opaque-resource methods whose sole return forwards a checked ownership
primitive establish a proven result root (`join`, outcome `value`, and copied
error/trace Strings). This permits another transfer after extraction without
reviving old moved bindings. The proof requires the checked concrete method and
rejects mutation/address exposure, indirect/bound aliases and ordinary factories;
live aliases to the returned graph still block publication.

Cancellation-aware waits and native lifetime/affinity reviews remain
later steps. The private handoff VM entry in `worker_internal.h` is for
the committed task implementation, not a bypass for host/source proof obligations.

## Scoped Shared callbacks

Shared adoption reuses the source handoff proof and runtime graph validation.
Distinct Shared wrappers are owned graph leaves: they may reference the same
control, while reusing one wrapper twice in a published graph remains invalid.
Clones and checked callback results establish independent ownership roots.

`concurrency_scoped_parameter_effects` supplements the ordinary parameter loan
summary. It checks every reference operation, including transitive helper calls,
against the protected parameter's origin. Ordinary handoff summaries still only
describe the selected parameter; unrelated references must not be discharged by
those weaker facts. Both caches are per-analysis-generation and fail closed on
allocation/recursion failures. Scoped callbacks reject retaining/returning the
loan, consuming it, structural graph mutation and unrelated reference operations.
Result type shapes also reject embedded references or unverified callable graphs.

Format 31 stores scoped summaries and each explicit reference parameter's
referent size, transfer shape, destructor and direct/indirect representation.
The loader checks these records before use. `vm_call_scoped` is private to the
resource implementation: it validates the callback and exact protected layout,
preserves worker isolation, enters synchronously on the owning VM, and unwinds
before returning to the lock owner. Workers may retain verified reference-using
callback/helper code as dependencies; their entry function still must prove all
reference accesses are discharged by a scoped boundary. Blocking synchronization
is a separate transitive effect, admitted for workers and rejected in this
scoped callback profile. Inline captures are copied; managed captures remain
unverified for scoped callbacks.

`concurrency_scoped_borrows` checks all managed/reference parameters together as
protected loan origins. This supports callbacks and helpers using several
protected inputs without treating the second input as an unrelated reference.
It has a separate generation cache; single-parameter and ordinary loan facts
retain their original meanings. Group summaries reject escapes from any input,
including references hidden in returned containers or retained closures. Helper
return loans may be copied into scalar results, but cannot leave the callback.
Group facts survive format 29 images and guide worker dependency admission.

`vm_call_scoped_many` validates each concrete borrow layout and stages callback
arguments in their original order. Shared multi-lock entry retains, sorts and
deduplicates control blocks before locking, then releases acquired locks in
reverse order on every exit. The same control can supply several callback
arguments; ownership publication still requires distinct owning wrappers.

Atomic handles are owned graph leaves, like Shared wrappers. Their immutable
prelude method implementations have reviewed inline/handle result contracts;
source mutation/address exposure cannot change a checked method. Integer value
operations do not retain argument storage or expose the control block. Clone and
constructor results establish owner roots, while ordinary factories and bound
result aliases remain conservative. Scoped parameter analysis follows Atomic
methods without mistaking their scalar results or cloned handles for escaped
loans. This permits Atomic handles inside protected owned graphs without allowing
unprotected object references across worker boundaries.

Format 30 adds Atomic resource kinds and operations. Image validation rejects
unknown operations and invalid widths; runtime entry checks artifact, handle kind,
width and argument/result bounds. Cloned controls pin the artifact independently
of frontend, image wrappers and worker lifetimes. Sequential consistency applies
to all scalar operations; reference counts use their separate lifetime ordering.

CancellationSource and CancellationToken are non-generic opaque resource types
with the same owned-leaf and immutable-method contracts. The source can request
the stop; token handles can only query/clone. Their shared atomic flag and artifact
remain valid after source wrappers or frontend/image wrappers are disposed.
Trusted resource definition bodies are distinguished from attempted user table
construction, so non-generic resources retain the same construction/inheritance
checks as generic handles. Format 31 adds their resource kinds and operations.
Worker parameters, moved captures, outcomes and protected owned graphs can carry
these explicit values. No thread-local cancellation accessor or automatic
worker-signature change is introduced.

Format 32 adds bounded Channel handles and structured send/receive results.
Direct public send calls are ownership boundaries: the compiler proves the
message graph and rejects outstanding aliases, borrowed/callable payloads and
indirect adoption. Result extraction has a checked independent-owner contract;
the result wrapper itself remains non-transferable. Scoped summaries distinguish
the borrowed queue/token from the consumed message. Blocking operations cannot
run while a Shared callback holds a protected borrow.

Transfer proofs allow a fresh owner created and handed off inside the same
dynamic branch or loop body. Each control child has a distinct region, and its
facts expire on exit. An outer owner, for-loop initializer owner, or outer binding
reassigned inside a branch still needs a path-sensitive proof and is rejected.
Resolved method receivers reused as argument zero are evaluated once by the
ownership, loan and boundary checks, matching bytecode evaluation.

Cancellation registration retains the shared state and serializes notification
with removal. Internal wake events preserve signals received before waiting.
Channel operations register while holding the queue mutex, release it to wait,
then reacquire and recheck queue/cancellation predicates. Notifications never
acquire that application mutex, avoiding reversed lock acquisition. Wait failure
removes both registrations before destroying stack-owned event storage; no
message changes owner until the queue operation commits.

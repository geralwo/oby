# Compiler metadata for concurrency boundaries

The compiler computes conservative capabilities for concrete functions after
type and ownership checking. This supplies the behavior analysis needed by
future Thread/Shared and callback boundaries. It does not expose a language
threading API, approve alias exclusivity, or change ordinary single-threaded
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

These reviews are compiler metadata only at this stage. They are not written
into bytecode images or matched against native implementations at runtime.
Before language worker/callback entry is exposed, the backend and runtime must
carry and validate the corresponding contracts and initialize any admitted
immutable program dependencies in the worker VM. A pure behavior summary alone
does not make the current `vm_call` API a checked cross-thread boundary.

## Value transfer requirements

`concurrency_transfer_requirements(type)` describes the entire type shape:
inline values, owned managed storage, callable values, borrowed references, and
unknown/dynamic storage. Flags combine through arrays, inline structs, object
fields, inheritance, and recursive nominal graphs. Callable-valued fields still
need environment/effect review. Raw/managed references remain borrowed even when
hidden inside aggregates; erased `object` storage remains unknown.

This query does not prove that a value graph is exclusively owned. In particular,
the existing binding ownership checker does not track outstanding aliases.
Thread spawn and Shared construction must additionally prove argument and capture
transfer, lender lifetime, and scoped-borrow escape constraints. Marking a
capture `move` records a requirement for that proof; it does not waive it.

No image version or serialized layout changes in this milestone. The summaries
belong to the frontend arena and disappear when it is freed; later integration
must copy reviewed metadata into owned artifact storage.

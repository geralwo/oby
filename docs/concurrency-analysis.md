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

No image version or serialized layout changes in this milestone. The summaries
belong to the frontend arena and disappear when it is freed; later integration
must copy reviewed metadata into owned artifact storage.

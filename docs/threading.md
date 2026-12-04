# Threads

`Thread::spawn(inputs..., worker)` runs a checked Oby function on a joinable
pthread. The last argument is the worker; preceding arguments match its concrete
parameters. Its return type determines `Thread<T>`.

```oby
sum_values := (int[] values) -> int {
    total := 0
    for (i := 0; i < values.length; i += 1) { total += values[i] }
    return total
}

main := () {
    values := [10, 20, 12]
    task := Thread::spawn(move values, sum_values)
    answer := task.join()
    print("${answer}\n")
}
main()
```

Spawn transfers the array even though `sum_values` only borrows its parameter.
The task owns it through execution and releases it afterwards. The parent cannot
use the transferred graph. Inline values are copied. Source checks reject live
aliases and borrowed references; completed lexical borrows are allowed. Inputs
are evaluated in order, followed by the worker expression. Fresh allocations and
proven local owners are supported, including fresh locals created and transferred
within a branch or loop body. Owners from outside that control region, arbitrary
factory results and unproved caller-owned parameters remain conservative.

Named workers and closures with explicitly moved captures are supported:

```oby
main := () {
    values := [42]
    operation := () [move values] -> int[] { return move values }
    task := Thread::spawn(move operation)
    result := task.join()
    print("${result[0]}\n")
}
main()
```

`join()` waits once and returns the worker's value, including owned arrays,
Strings and admitted concrete data graphs. Ownership moves into the joining VM;
the result keeps ordinary scope cleanup. `Thread<void>.join()` returns void.
Worker failure propagates through the VM error path with a copied worker trace.
A second join is an error. A named `task.join` method value borrows its receiver,
so the handle's owner must remain alive through that call.

## Recoverable results

`join_result()` waits for the same work and returns a `ThreadOutcome<T>`.
Worker failure becomes outcome data, allowing the caller to choose a fallback:

```oby
double_number := (int n) -> int { return n * 2 }
main := () {
    task := Thread::spawn(21, double_number)
    outcome := task.join_result()
    if outcome.ok() {
        value := outcome.value()
        print("${value}\n")
    } else {
        print("Worker failed: ${outcome.error()}\n${outcome.trace()}\n")
    }
}
main()
```

- `ok()` reports worker success as int 0/1. A successful null value is still success.
- `error()` and `trace()` return independent String copies. Both are empty on success.
- `value()` transfers a successful value once. A failed outcome propagates its
  recorded worker error if extraction is attempted; a second extraction is an error.
  `ThreadOutcome<void>.value()` returns void and also consumes the outcome's value once.

`join()` and `join_result()` share one join claim: neither can be called after
the other on the same thread. Outcomes are opaque, own untaken successful values,
and remain valid after the thread handle is cleaned up. Outcome cleanup destroys
an untaken value. `ok()` continues to describe worker success after extraction;
it does not indicate that a value is still available. Named outcome methods
borrow their receiver, whose owner must stay alive through the call.

Direct `join()` and `value()` results have runtime-backed ownership contracts,
so an exclusively held managed result can be moved into a subsequent worker.
Live aliases still prevent that transfer. Bound/indirect result calls and ordinary
user factories keep their conservative transfer requirements.

Allocation, invalid-handle/layout and OS join errors still raise VM errors.
Outcome allocation and mutex setup happen before claiming the join, so failed
setup does not consume it. This API recovers worker failures without turning
infrastructure errors into a null `ThreadOutcome` value.

## Lifetime and current limits

Handles are opaque and can only be created by spawn. They cannot be constructed
as table literals or subclassed. Ordinary handle aliases follow the existing
owning/borrowed binding rules. On owner cleanup, an unjoined handle waits for its
worker and discards any untaken result or error; call `join()` or `join_result()` to observe errors.
Cleanup only joins: it does not request cancellation or forcibly stop the worker.
Workers return normally, so a worker that never finishes also prevents cleanup
from finishing.
Allocation and launch errors unwind evaluated arguments and committed task data.
Thread launch failure raises a VM error rather than returning a null handle.

Workers have independent VM stacks and runtime contexts. Immutable code, verified
function dependencies and pinned String constants are shared. Workers cannot use
mutable program globals, borrowed mutable heap captures, unreviewed native calls
(including worker printing), indirect calls or raw-reference operations. Some
lowered native helpers are rejected by runtime admission. Nested spawn/join and
passing thread handles across worker boundaries remain unverified. Keep graphics
and audio operations on their required threads.

The initial target is Linux x86-64/WSL. Source execution, format **38** images,
`oby-run` and bundles use the same runtime; rebuild older artifacts.
The public concurrency API is Thread creation, joining and recoverable results.
See [concurrency analysis](concurrency-analysis.md)
for source proofs and runtime ownership transactions.

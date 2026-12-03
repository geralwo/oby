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
proven local owners are supported; arbitrary factory results, heap transfers in
dynamic branches/loops and unproved caller-owned parameters remain conservative.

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

Handles are opaque and can only be created by spawn. They cannot be constructed
as table literals or subclassed. Ordinary handle aliases follow the existing
owning/borrowed binding rules. On owner cleanup, an unjoined handle waits for its
worker and discards any untaken result or error; call `join()` to observe errors.
Allocation and launch errors unwind evaluated arguments and committed task data.
Thread launch failure raises a VM error rather than returning a null handle.

Workers have independent VM stacks and runtime contexts. Immutable code, verified
function dependencies and pinned String constants are shared. Workers cannot use
mutable program globals, borrowed mutable heap captures, unreviewed native calls
(including worker printing), indirect calls or raw-reference operations. Some
lowered native helpers are rejected by runtime admission. Nested spawn/join and
passing thread handles across worker boundaries remain unverified. Keep graphics
and audio operations on their required threads.

The initial target is Linux x86-64/WSL. Source execution, format **26** images,
`oby-run` and bundles use the same runtime; rebuild older artifacts.
Recoverable `join_result()`, shared handles, channels, atomics and cancellation
tokens remain planned extensions. See [concurrency analysis](concurrency-analysis.md)
for source proofs and runtime ownership transactions.

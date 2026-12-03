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
Allocation and launch errors unwind evaluated arguments and committed task data.
Thread launch failure raises a VM error rather than returning a null handle.

Workers have independent VM stacks and runtime contexts. Immutable code, verified
function dependencies and pinned String constants are shared. Workers cannot use
mutable program globals, borrowed mutable heap captures, unreviewed native calls
(including worker printing), indirect calls or unprotected raw-reference operations. Some
lowered native helpers are rejected by runtime admission. Nested spawn/join and
passing thread handles across worker boundaries remain unverified. Keep graphics
and audio operations on their required threads.

The initial target is Linux x86-64/WSL. Source execution, format **32** images,
`oby-run` and bundles use the same runtime; rebuild older artifacts.
Automatic cancellation at Thread cleanup and general Mutex/ConditionVariable
APIs remain planned extensions. See [concurrency analysis](concurrency-analysis.md)
for source proofs and runtime ownership transactions.

## Protected shared data

`Shared<T>` adopts an exclusively owned value. Plain assignment creates an alias;
`clone()` creates a distinct owning wrapper around the same protected storage.
Only the wrappers and their shared control block use reference counting.

```oby
Counter := type { value := 0 }
type CounterAccess = (ref<Counter>) -> int
increment := (ref<Counter> counter) -> int {
    counter.value += 1
    return counter.value
}
count_work := (Shared<Counter> counter, int amount) {
    for (i := 0; i < amount; i += 1) { counter.with_lock(increment) }
}
main := () {
    Counter data = {}
    counter := Shared<Counter>(move data)
    worker := Thread::spawn(counter.clone(), 100, count_work)
    worker.join()
    CounterAccess operation = increment
    assert(counter.with_lock(operation) == 101)
}
main()
```

`with_lock` calls a verified `(ref<T>) -> R` operation synchronously under the
mutex and returns R. A scalar copy or an independent owned String/array may leave
the call. The protected reference, its projections, and containers or closures
retaining them cannot escape. Named functions, stable function aliases, and
closures capturing inline copies are supported. Helpers must prove that reference
operations originate from the protected borrow; unrelated raw references,
unreviewed natives, mutable globals and unverified indirect calls are rejected.
Callback failures unwind before the runtime releases the mutex, preserving the
copied error and trace. Later operations can acquire the same lock.

The current profile permits reads and inline field/element writes. Structural
graph mutation requires further borrowing work. Blocking synchronization effects propagate through helpers, so
a nested `with_lock` cannot hide behind an ordinary function call. Runtime guards
also reject recursive/nested acquisition before blocking. Direct checked
constructors and clones establish ownership roots; indirect constructor values
are rejected, and arbitrary user factories remain conservative. Adoption rejects
outstanding aliases, borrowed graphs and arena/scratch storage. Existing protected
handles can be adopted as owned graph leaves, retaining their own controls.

Every owning wrapper keeps its control alive; the final release destroys the
protected value with its retained artifact/schema. A worker receives a distinct
wrapper through the ordinary checked ownership handoff. Its cleanup releases
that wrapper without invalidating the parent's clones. The artifact stays alive
until all protected values and callbacks using it are finished.

## Locking several Shared values

`Shared::with_locks(handles..., operation)` accepts one or more Shared handles,
which may protect different types. Its callback takes a corresponding non-moving
`ref<T>` parameter for each handle and returns R with the same escape checks as
`with_lock`.

```oby
move_one := (ref<Account> from, ref<Account> to) {
    from.balance -= 1
    to.balance += 1
}
Shared::with_locks(source, destination, move_one)
```

The helper evaluates handle arguments in order, followed by the callback.
It locks each distinct control block once in a stable order, independently of
argument order. The callback receives references in argument order. Repeating a
handle, or passing clones of the same handle, passes aliases to the same value;
it does not attempt to acquire that mutex twice. Opposite argument orders in
different workers therefore use the same lock order.

Every lock is released after normal return or callback failure. Failure to acquire
a later lock releases earlier acquisitions; staging and layout failures also
leave the locks usable. A callback error preserves writes already performed;
locking does not provide transaction rollback. Nested acquisitions inside the
callback remain rejected: include all required handles in one `with_locks` call.
See [the runnable account/ledger example](../tests/shared_multilock_test.oby).

## Atomic integers

`Atomic<T>(value)` creates shared integer storage. T must be an integer or byte
scalar; floating-point, object, array and reference types are rejected. Operations
use sequential consistency and expose no weaker memory-order settings.

| Method | Result |
| --- | --- |
| `load()` | Current T. |
| `store(value)` | void. |
| `exchange(value)` | Previous T. |
| `compare_exchange(expected, desired)` | Previous T; replaces it with desired only if it equals expected. |
| `fetch_add(amount)`, `fetch_sub(amount)` | Previous T; arithmetic wraps to T's integer width. |
| `clone()` | A distinct owning handle to the same storage. |

Compare-exchange is strong: `previous == expected` means the replacement
succeeded, with no spurious failure. Expected and desired are passed by value.
All scalar values remain valid results; infrastructure errors use the VM error
path. Value operations allocate no heap storage.

```oby
add_work := (Atomic<int> counter, int amount) {
    for (i := 0; i < amount; i += 1) { counter.fetch_add(1) }
}
main := () {
    counter := Atomic<int>(0)
    worker := Thread::spawn(counter.clone(), 100, add_work)
    worker.join()
    previous := counter.compare_exchange(100, 101)
    assert(previous == 100)
    assert(counter.load() == 101)
}
main()
```

Plain assignment retains ordinary alias semantics. Clone before transferring a
handle while the parent keeps using the value. Worker arguments, explicit moved
closure captures and owned return values support Atomic handles. They may also
be stored in admitted owned graphs or Shared storage; cloning one inside a
protected callback returns an independent handle. Final wrapper release destroys
the control and releases its artifact. Atomics protect individual scalar
operations; use Shared locking for compound invariants involving other data.
See [the runnable Atomic example](../tests/atomic_test.oby).

## Explicit cooperative cancellation

Cancellation is a shared stop flag. `CancellationSource()` owns permission to set
it with `cancel()`. `source.token()` creates an owning read-only handle that can
query `is_cancelled()` (int 0/1). Both types support explicit `clone()`; ordinary
assignment keeps alias semantics. Source clones can request the same stop, and
cancel is idempotent. There is no separate Thread-specific token type or accessor.

```oby
do_work := (CancellationToken stop) -> int {
    completed := 0
    while not stop.is_cancelled() { completed += 1 }
    return completed
}
main := () {
    stop := CancellationSource()
    worker := Thread::spawn(stop.token(), do_work)
    stop.cancel()
    completed := worker.join()
}
main()
```

Workers receive tokens as ordinary arguments or explicitly moved captures.
Setting the flag does not terminate an OS thread or raise an error in the worker;
the worker checks it and returns normally. The flag is monotonic, with no reset.
Queries and requests allocate no heap storage and use sequentially consistent
atomic access. Tokens keep the state/artifact alive independently of source
handles. Dropping a handle releases its ownership; request the stop explicitly
before joining workers that depend on it. Source/Token factories and methods are
opaque checked resource operations, and tokens cannot call `cancel()`.

Channel waits accept these tokens and wake when cancellation is requested.
Automatic Thread-owner cancellation remains pending; a token alone does not
interrupt an unrelated blocking native call.
See [the runnable example](../tests/cancellation_test.oby).

## Bounded channels

`Channel<T>(capacity)` transfers messages between threads in FIFO order.
Capacity must be positive. Clone the handle when another worker needs its own
owner. `send(move value)` waits for space; `receive()` waits for a message.
`try_send` and `try_receive` return immediately. All four accept an optional
`CancellationToken` as their last argument.

```oby
produce := (Channel<int[]> queue) {
    values := [10, 20, 12]
    sent := queue.send(move values)
    queue.close()
}
main := () {
    queue := Channel<int[]>(1)
    worker := Thread::spawn(queue.clone(), produce)
    received := queue.receive()
    if received.ok() {
        values := received.value()
        print("${values[0]}\n")
    }
    worker.join()
}
main()
```

Send results expose `ok()`, `closed()`, `cancelled()` and `full()`; receive
results expose `ok()`, `closed()`, `cancelled()` and `empty()`. These queries
return int 0/1. `full()` and `empty()` describe unsuccessful try operations.
A successful receive transfers its payload through `value()` exactly once.
A successful null payload still reports success.

Every completed send takes ownership of its argument. If it reports closed,
cancelled or full, its result owns the unsent message: `unsent()` recovers that
message exactly once. Dropping the result discards it. Allocation, invalid-layout
and OS wait failures raise VM errors and preserve the original message owner
until normal error cleanup. Result status remains available after extraction.

`close()` is idempotent and wakes blocked senders and receivers. New sends fail;
receivers drain already queued messages before reporting closed. Cancellation
wakes blocked operations and reports cancelled without changing the queue.
When already requested, cancellation takes precedence over queue availability
and closure. Racing requests may follow a completed transfer; cancellation does
not undo it. Final queue cleanup destroys every remaining message once.

Element types must be concrete inline values or admitted exclusively owned
graphs. Borrowed references and function payloads are currently rejected. Managed
send payloads require a direct checked send call so the compiler can prove the
handoff; bound send function values are rejected. Extract a payload before moving
it elsewhere; channel result objects themselves are not transferable yet.
See [the runnable producer/consumer and recovery example](../tests/channel.oby).

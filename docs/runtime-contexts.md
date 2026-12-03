# Runtime contexts and host callable entry

The runtime supports independent VMs running concurrently and synchronous native
calls back into the same VM. This is the execution foundation for future language
threads and C callbacks. `Thread`, `Shared`, libffi callback trampolines, and
cross-thread callback dispatch are still pending.

## Preparing and retaining code

Initialize a VM with the artifact's global size and its native host, then call
`vm_prepare(&vm, program->main, &error)`. Preparation resolves native imports and
retains immutable artifact storage without running top-level code. On success,
the frontend, source, and `BytecodeProgram` or `Image` wrapper may be freed. The
VM retains functions, constants, imports, and destruction schemas until
`vm_close`. Native host resources remain host-owned and must outlive the VM.

`vm_run` prepares implicitly and executes the top-level program. Its first run
preserves host-initialized globals; later runs destroy/reset previous globals
before executing again. A VM binds to one program. Manually assembled functions
without managed artifact storage must remain alive through all calls and cleanup.

## Invoking a function or closure

`vm_call` borrows a concrete Function or Closure from the prepared program:

```c
int32_t input = 40, output = 0;
VMError error;
int status = vm_call(&vm, (Obj *)answer, &input, sizeof input,
                     &output, sizeof output, &error);
```

Here `answer` has signature `(int) -> int`. Inputs use the concrete packed Oby
parameter layout, not the C native argument layout. Their byte count must equal
`Function.parameter_bytes`; output capacity must cover `Function.result_bytes`.
The host must run any needed top-level initialization before invoking functions
that use initialized globals. Program entry itself is invoked with `vm_run`.

Callables and borrowed inputs must remain alive throughout the call. Rejected
entry leaves input ownership with the host. Once accepted, move parameters belong
to the VM, including on runtime failure. Successful owned results belong to the
host; destroy them with the retained schema and `Function.result_drop` before
closing the VM, or retain the schema separately. `DROP_NONE` requires no drop.
Output buffers are written only after successful return.

An invocation appends an aligned frame beyond the suspended frame's full extent.
The VM reserves its stack address range once, so native argument/result pointers
remain valid across nested calls. Each callback uses a fresh runtime context;
scratch strings, native errors, and arena selection are restored when it returns.
A failure unwinds only that invocation. `VMError` copies the message and trace,
so the host can inspect them after code or VM disposal and can handle an inner
failure without poisoning the outer call.

## Threads and mutable state

A VM admits one OS thread at a time. Same-thread nested `vm_call` is supported;
concurrent entry from another thread fails. An idle VM can migrate to another
thread when the host synchronizes its use. `vm_prepare`, `vm_run`, and `vm_close`
reject active invocations, including same-thread calls. Direct field access and
`vm_last_error` require the owning thread or host synchronization while idle.
Admission checks do not replace synchronization of VM object lifetime itself.

Runtime contexts hold allocation-arena selection, string-builder scratch, native
and I/O errors, random state, and debug poison lists. Outside VM execution these
use a thread-local ambient context, cleaned up at thread exit. Context disposal
releases caches, not user values or the selected arena. Allocation statistics are
thread-local; optional VM statistics use atomic process totals. Drop schemas and
artifact storage use atomic reference counts. Ordinary mutable Oby objects still
require exclusive ownership or host synchronization.

The built-in native registry serializes registration and publishes stable catalog
snapshots; native invocation holds no registry lock. Registered declaration names
and signatures are copied. Native C argument blocks and frame bases honor natural
alignment, while ordinary Oby parameters remain packed. Image format 23 includes
result-size and destruction metadata; older images must be rebuilt.

Buffered stdout is process-wide and synchronized. Each buffered output call,
direct `io::write` to stdout, and explicit flush takes the same mutex, preserving
whole-call ordering across VMs. Blocking stdout can block other stdout writers;
it does not hold a VM admission or native registry lock for another VM.

Input read-ahead belongs to the descriptor number, independently of VM and thread
lifetime. Descriptor calls serialize complete reads, seeks, tell, and
close operations. A short table lock pins each descriptor's state before waiting
for its own mutex; it is released before blocking I/O. Unrelated descriptors can
make progress while one reader waits for input. Empty unused entries are freed;
entries with unread bytes remain until consumed, successfully sought, or closed.
There is no fixed sixteen-descriptor buffer limit.

Mixed character/line/raw/fresh-buffer reads consume the same buffered bytes.
Tell and relative seek account for read-ahead; failed seeks preserve it. Native
close discards it before the descriptor number can be reused. Descriptor-state
allocation failure
returns the native's typed failure value and records the error without consuming
input, changing position, or closing the descriptor. Calls can block behind
another operation on the same descriptor; cancellation of a blocked OS read is
not implemented.

Hosts must coordinate descriptor lifetime: finish its users and close through
`io::close` before reuse. External `close`/`dup2`, duplicated descriptors sharing
one OS file position, and raw host reads bypass this
table and require host coordination. Locking individual native calls does not
make a sequence of calls an atomic transaction or protect caller-owned byte
arrays from unrelated mutation. Raw writes remain outside the input lock so
socket writes can progress during a blocked read on the same socket. Existing
kernel-position semantics of raw writes
are unchanged; callers mixing buffered reads and writes should explicitly seek
to the intended position.

## Terminal and input session ownership

Terminal modes and the decoded stdin batch are process-device resources. They
are shared across VMs and survive VM/context disposal. Mode changes, saved
termios state, and explicit/exit-time restoration use one mutex. The application
owns the terminal session and coordinates sequences spanning several calls;
individual call locking does not give each VM an independent terminal.

The input decoder has its own mutex around poll/wait, queries, snapshot creation,
and shutdown. Its reads consume stdin read-ahead from the descriptor layer and
hold stdin's lock across readiness checking and read. Returned text is an owned
copy. One event loop must coordinate polling and queries: another poll starts a
new shared batch. `input_shutdown` clears keys, modifiers, mouse state, partial
sequences, and text storage; it waits for an active call and cannot cancel a
blocked `input_wait`. Hosts must finish waits before shutdown or replacing stdin.
Terminal mode transitions and competing consumers of stdin remain application
session decisions. Lock order is decoder/terminal, then descriptor/output; no
descriptor or output operation enters the decoder or terminal locks.

## Native package ownership

SDK package instances admit one export call at a time. Overlapping and recursive
calls fail immediately before adapter code runs; separate instances may overlap.
Errors are copied into the calling runtime context while the instance is still
guarded, so calls on another thread cannot change a returned error message.
Retain borrowed error pointers only until the next native call in that context
or its disposal; `VMError` owns its own copy.

The host owns package/project setup, loading, mutation, and destruction and must
keep descriptor/code/service contexts alive through VM/global cleanup. Perform
these lifecycle operations exclusively, outside execution. After loading, project
declarations/resolvers and libffi call metadata may be read concurrently; SDK
state still follows per-instance exclusion. An idle instance can migrate only
when the adapter's library/device and service-context rules permit it. Separate
instances do not make shared library globals safe. Direct C declarations likewise
describe ABI, not thread safety, affinity, or raw-pointer lifetime guarantees.

Process arguments, environment/locale setup, and external resource configuration
require host startup/lifecycle coordination. Graphics/audio affinity, checked
concurrency boundaries, foreign-thread callbacks, and language Thread/Shared APIs
remain later plan steps; this runtime work does not infer those contracts.

# Memory in Oby 0.9

Oby provides automatic lexical cleanup and explicit manual allocation. The
compiler tracks ownership of bindings and storage. There is no borrow checker,
allocation ownership graph, garbage collector, or per-object reference count.
The programmer keeps references valid and ownership acyclic.

## Values and references

Integers, floats and packed values copy inline. Heap values are pointers.
A fresh heap result assigned to an ordinary binding receives automatic cleanup:

```oby
run := () {
    text := "hello ${42}"
    alias := text
    print(alias)
} // text is destroyed; alias has no separate cleanup
```

Plain aliases do not acquire ownership. Replacing an owning local destroys its
old value immediately. Returning, breaking and continuing clean up exited
scopes. Ignored owning results and expression temporaries are also cleaned up.
References into destroyed values dangle; the compiler does not prove lifetimes.

Inheritance permits borrowed base views of a derived allocation. Its concrete
owner retains the complete cleanup schema; transferring ownership into a base
type is rejected in bindings, fields, returns, move parameters and containers.
Destroy concrete owners rather than polymorphic base references. Inheritance
adds no runtime descriptor, lifetime extension or reference counting.

`ref<T>` is a non-owning, pointer-sized reference. It works with heap objects,
inline values, scalar values, other reference slots and opaque `void` targets.
There is no wrapper allocation, lifetime extension, borrow checker or special
field-access syntax.

```oby
int a = 1
int b = 2
ref<int> number = a          // declaration implicitly takes a's address
number = 10                 // write through: a becomes 10
number = ref b              // explicitly rebind to b
ref<int> copy = number      // copy the pointer
ref<ref<int>> nested = ref number
nested = ref a              // changes number to point to a
// nested = a               // error: its immediate target holds ref<int>, not int
number = null               // clear number; does not modify a
```

An RHS of the reference's own type rebinds it; an RHS of its immediate target
type writes through once. Null always clears the reference itself. Arithmetic,
interpolation and typed value contexts read an inline target through one level.
Comparing two storage references compares their addresses; comparing one with
null tests its address. Reference fields and array elements follow the same
write/rebind rules. Compound assignments evaluate the target once.

`ref value` explicitly takes the address of existing storage. A reference
initializer or `ref<T>` parameter can take an address implicitly when its
argument has exactly the required target type. Temporary values and inline
fields of temporaries are rejected. An exact value overload wins for a plain
value; an exact reference overload wins for a reference argument. An implicit
exact-target reference match precedes ordinary numeric widening; competing
reference conversions are diagnosed as ambiguous.

`ref<T>(value)` is the explicitly typed construction form:

```oby
int value = 3
pointer := ref<int>(value)          // address of value; result is ref<int>
copy := ref<int>(pointer)           // copy the existing pointer
nested := ref<ref<int>>(pointer)    // address of the pointer binding
empty := ref<int>(null)            // null reference with an explicit type
// invalid := ref<double>(value)   // error: different target type
// invalid := ref<int>(42)         // error: temporary value
```

The argument must be a matching reference, addressable storage of exactly T,
or null. There is no numeric conversion, reinterpretation, allocation or lifetime
extension. Expressions returning a matching reference can be copied; temporary
values cannot be turned into lasting storage. `ref pointer` always takes the
address of that binding, whereas `ref<int>(pointer)` copies it when it already
has type `ref<int>`.

A reference default may point into the same object. Each instance initializes
its own pointer after the preceding field:

```oby
type Counter = {
    int value = 3
    pointer := ref<int>(value)
}
Counter counter = {}
counter.pointer = 10
assert(counter.value == 10)
```

Heap values already carry object identity: a reference aliases the original
object and does not follow replacement of its owning variable. Copying an
object reference rebinds a heap alias; it does not copy object bytes. References
to inline values and other reference bindings instead denote their storage.

`ref<void>` transports an opaque address and supports copying/null/equality,
without dereferencing, pointer arithmetic or implicit integer conversions.
Foreign allocations must use the library's release API, not Oby object cleanup.

Addressable locals remain stable across ordinary nested calls and stack growth.
Their storage is naturally aligned for native C access. References can still
dangle after a local's scope ends, its object is freed/replaced, or its backing
array is resized. The programmer controls those lifetimes. A reference to a
captured inline value points into that closure's capture copy, not the original
local; references captured as values continue to alias their original targets.
Mutable references into read-only array/string storage are rejected.

Generic `ref<T>` now always remains a reference, including for inline T.
Collection `at`/`key_at`/`value_at` accessors expose actual element references.
`Map.get` takes a reference fallback so a missing-key result never points to a
dead by-value parameter. For scalar fallbacks, declare a value first:

```oby
int missing = -1
ref<int> result = counts.get(key, missing)
```


## Function contracts

Ordinary parameters are references to their arguments. A `move T` parameter
takes ownership on entry; callers use ordinary call syntax:

```oby
Node := type { value := 0; Node child = null }
consume := (move Node node) { print("${node.value}\n") }
identity := (ref<String> text) -> ref<String> { return text }

run := () {
    node := Node()
    consume(node)
    // node remains a readable alias while its referent is alive.
    // consume destroyed it on return, so using node here would dangle.
}
```

`-> T` returns ownership for heap types; `-> ref<T>` returns a reference.
Function types preserve both modes: `(move Node) -> Node` differs from
`(Node) -> Node` and `(Node) -> ref<Node>`. Owning handoffs require a fresh
value, owning binding, manual binding or explicitly extracted value. An alias
cannot be handed off, even when it points at an owned allocation.

After a local handoff, its pointer remains available as a reference. It cannot
be handed off again until assigned another owning value. Conditional handoffs
use a compiler-generated local cleanup flag. This is binding bookkeeping, not
alias or lifetime analysis.

## Owning storage and extraction

`T` fields and collection elements own heap values; `ref<T>` slots reference
them. `List<Node>` owns its nodes; `List<ref<Node>>` owns only its backing
storage. `Map<String, ref<Node>>` owns keys and references values.

| Operation | Owning `T` storage | `ref<T>` storage |
|---|---|---|
| Insert | Takes ownership of heap values | Copies references |
| Read | Returns a reference view | Returns a reference |
| Replace | Destroys old owned value | Replaces reference |
| Pop/remove with result | Returns ownership | Returns reference |
| Destroy | Destroys owned contents | Destroys storage only |

Use `child := move parent.child` to extract ownership. It clears the field to
null and evaluates its address once. `move array[index]` similarly clears the
slot without changing length. Collection `pop`/`remove` provide ownership-taking
results. There is no separate `take()` primitive. `move local` transfers its
cleanup obligation while keeping its alias pointer; `move global` clears the
global slot because it is storage.

Globals own fresh initializers and release them on replacement or VM shutdown.
Reading a global is a reference view. Declare `ref<T>` globals for aliases.
A direct `malloc<T>()` global initializer remains manual.

Immutable program constants, including string literals, may be shared in owning
slots: their destructor does nothing. Use `.copy()` when mutable independent
storage is required. Owning repetition of a mutable heap value requires copies;
reference repetition is supported.

## Manual allocation

`malloc<T>()` returns an initialized manual heap allocation: object defaults run,
arrays start empty (fixed arrays are zero/null initialized), and String starts
empty. No automatic root cleanup is installed. `free(value)` performs typed
recursive destruction of its owned fields/elements and releases the allocation.

```oby
Node := type { value := 0; Node child = null }
run := () {
    node := malloc<Node>()
    node.value = 42
    node.child = Node()
    free(node)
}
run()
```

Storing a manual allocation into owning storage or passing it to a move parameter
transfers responsibility. Binding an ordinary alias does not. Returning a manual
allocation as `T` gives its caller ownership; use `ref<T>` to preserve a manual
lifetime. `free` on a recognized owning binding cancels its cleanup; freeing an
owning global also clears its slot.

`free` through an arbitrary reference is a programmer-controlled raw release.
It cannot find and cancel another binding's cleanup. Do not free an alias of an
automatically owned value and then let that owner destroy it again. There are no
dynamic duplicate-owner, dangling-reference or cycle checks. Null and immutable
program constants need no release. An opaque `object` cannot erase a concrete
owning value's destruction layout; retain its concrete type or design an explicit
typed destructor callback.

## Copies and closures

Copies are ordinary functions or methods; no implicit deep-copy protocol runs.
Strings provide `.copy()`. Collection copy/filter helpers require a copier for
owned heap elements. Inline and reference elements copy directly. The prelude
uses `is_owned<T>()`, a compile-time boolean query, to select these policies.
A missing required copier reports a runtime error through `panic`.

Closures copy inline captures and reference ordinary heap captures by default.
Use an explicit capture list to transfer ownership when constructing a closure:

```oby
factory := () -> () -> int {
    state := [7]
    return () [move state] -> int { return state[0] }
}
```

The closure destroys owned captures with itself. Bound method values reference
the receiver; keep that receiver alive. Captured bindings are immutable, while
fields of captured objects remain mutable.

## Compiler and host lifetime

The object header is 8 bytes and contains no owner pointer or descriptor pointer.
A shared program schema describes typed destruction. Generated normal-path
cleanup and function cleanup tables handle lexical exits and VM errors. Scalar
loops have no scope entry/exit instructions or ownership registrations.

Compiled artifacts own their constants, function names and schemas independently
of frontend/source buffers. See [backends](backends.md) for the host boundary.

Embedding hosts must retain the destruction schema to destroy manual data after
VM/frontend teardown (`drop_schema_retain`, `ob_destroy`, `drop_schema_release`).
Keep the compiled program alive while manual values reference its constants,
functions, methods or code. Retaining a schema alone does not retain callable
code or constants. Native move parameters must implement their declared cleanup
contract; C APIs handling opaque ownership need an explicit destructor/context.

The previous borrow checker is preserved on `archive/borrow-checker` at
`6ecc82c`; the runtime ownership model is preserved on `archive/runtime-ownership`
at `8221967150ad0418704dbb80940626a71d67beba`.

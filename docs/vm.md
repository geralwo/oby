# The OBY virtual machine

OBY compiles to bytecode for a small **register-based** VM (`src/vm/`). The
compiler gives every value a byte offset on the stack and a size from its type;
the VM executes 64-bit instructions against a byte-addressed stack.

This document describes the machine as it is implemented today.

## 0. Why this shape

- **Register-based, not stack-based.** Static typing makes allocation easy —
  every expression's type is known before codegen, so a slot per local and
  temporary is mechanical, with no spilling heuristics. `a = b + c` is one
  `ADD a b c` instead of `LOAD b; LOAD c; ADD; STORE a`, and dispatch dominates
  execution cost. Lua 5.4 is register-based and among the fastest dynamic VMs.
- **Typed opcodes.** Static types let the compiler emit `ADD_INT`/`ADD_FLOAT`
  and skip tag dispatch entirely.
- **Byte addressing.** A register is a byte offset, not a `Value` slot, so a
  packed value costs exactly its bytes (`vec3i` is 12, not 16) and packed types
  can live inline with no allocation.
- **64-bit instructions.** Byte offsets need 16 bits, so 32-bit instructions
  cannot hold two offsets plus an opcode. `op:8 | A:16 | B:16 | C:16 | N:8`
  costs 2× code size, which is irrelevant at script scale; the alternative (a
  per-function offset table) would add a table load to every operand.
- **Closures are explicit.** A function literal that uses an enclosing local is
  compiled as a closure: the compiler copies the captured values into a heap
  `Closure` and the body reads them with `GETUPVAL`. There is no implicit
  environment pointer and no GC — a closure is freed like any heap value.

## 1. Values on the stack

A stack value is one of two representations:

| Representation | Types | Size |
|----------------|-------|------|
| **Tagged** | `String`, `Array`, `{}` objects, functions, closures, `null` | 8 B (a pointer to the `Obj`) |
| **Packed** | `byte` 1, `int`/`uint`/`float` 4, `int64`/`uint64`/`double` 8 | raw bytes |
| **Packed (user)** | `NAME = struct BASE[N]` | `N × sizeof(BASE)` bytes |

A tagged value is a bare pointer to a heap value (`include/core/object.h`);
`null` is `NULL`, and the kind lives in the object's own header. A packed value
is just its bytes — no tag, no allocation. `vec3i = struct int[3]` is 12 bytes
on the stack; a `String` is 8.

Instructions that touch packed data carry a **`ValueKind`** in their `N` field
(`include/bytecode/opcode.h`), so the VM never guesses a width:

| Kind | Meaning |
|------|---------|
| `KIND_TAGGED` | a pointer to an `Obj` |
| `KIND_BYTE` | 1 byte |
| `KIND_INT32` / `KIND_FLOAT32` | 4 bytes |
| `KIND_INT64` / `KIND_FLOAT64` | 8 bytes |

A user packed type is **not** a scalar: `kind_of` classifies it as
`KIND_TAGGED` so it is byte-copied, never converted or arithmetically mixed.
Member access (`v.x`) and constant indexing (`v[0]`) are pure offset arithmetic
on the value's storage — the compiler folds `index × sizeof(element)` into the
byte offset, so no opcode is needed. Writes to a copy (a global, or a packed
member of an object) are read-modify-written by the compiler.

**Objects** store their fields C-aligned too: an `Object` is the shared `Obj`
header plus the field bytes in the same allocation, and the compiler lays each
field out at its natural alignment, padding the object to its own. `GETFIELD`/`SETFIELD` are
therefore plain `memcpy`s — a packed field is inline, a tagged field is a
pointer. `String` and `Array` are heap values too (the same header) but
not `Object`s: their intrinsic fields (`buffer`, `length`) are addressed by
index and computed by the VM.

## 2. Instructions

An instruction is 64 bits:

```
op:8 | A:16 | B:16 | C:16 | N:8
```

`A`, `B`, `C` are register offsets (bytes from the frame base) or small
immediates; `N` is a `ValueKind` or an auxiliary field. `OP_BX` reads a 32-bit
operand from `B+C`; `OP_SBX` sign-extends it for jumps.

| Opcode | Operands | Effect |
|--------|----------|--------|
| `HALT` | — | stop execution |
| `LOADK` | `A Bx N` | `R[A] = K[Bx]`, as kind `N` |
| `LOADNIL` | `A` | `R[A] = null` |
| `ZERO` | `A B` | zero `B` bytes at `R[A]` |
| `DROP_TYPED` | `A Bx` | destroy `R[A]` using schema type `Bx` |
| `DROP_IF` | `A B C` | destroy `R[A]` as type `C` when local byte `R[B]` is set |
| `STORE_DROP` | `C` | static destructor metadata following an owning store |
| `EXTRACT_FIELD` `EXTRACT_INDEX` `EXTRACT_UPVAL` | varies | move from and clear an owning slot |
| `NEWSTRING` | `A` | allocate an initialized empty manual string |
| `MOVE` | `A B` | copy one tagged value |
| `MOVEN` | `A B N` | copy `N` bytes |
| `GETGLOBAL` | `A Bx N` | copy `N` bytes from `G[Bx]` to `R[A]` |
| `SETGLOBAL` | `A Bx N` | copy `N` bytes from `R[A]` to `G[Bx]` |
| `SETGLOBAL_TAGGED` | `A Bx N` | replace a tagged global; adjacent static metadata describes old-value destruction. |
| `MOVE_GLOBAL` | `A Bx` | transfer a tagged global into `R[A]` and clear its old slot |
| `MANUAL_OBJECT` `TAKE_ARG` `PROMOTE` `ADOPT` `RELEASE` `COLLECT` | reserved | legacy no-ops, not emitted |
| `ADD_INT` `SUB_INT` `MUL_INT` `DIV_INT` `MOD_INT` | `A B C N` | integer arithmetic, kind `N`; a zero divisor is a runtime error |
| `ADD_FLOAT` `SUB_FLOAT` `MUL_FLOAT` `DIV_FLOAT` | `A B C N` | float arithmetic, kind `N` |
| `NEG_INT` `NEG_FLOAT` | `A B N` | negate |
| `EQ` `NE` `LT` `GT` `LE` `GE` | `A B C N` | compare, result is a raw `int32` 0/1 |
| `EQPACKED` `NEPACKED` | `A B C N` | compare `N` bytes of packed data, result is a raw `int32` 0/1 |
| `NOT` | `A B N` | logical not, result is a raw `int32` |
| `JMP` | `sBx` | `pc += sBx` |
| `TEST` | `A N` | if `R[A]` is truthy, skip the next instruction |
| `GETFIELD` | `A B C N` | copy `N` bytes from `R[B].field[C]` to `R[A]` |
| `SETFIELD` | `A B C N` | copy `N` bytes from `R[C]` to `R[A].field[B]` |
| `NEWOBJ` | `A Bx N` | allocate an object with `Bx` bytes of field storage; `N` reserved |
| `NEWARRAY` | `A B C N` | allocate an array with element size `B` and capacity `C`; `N` reserved |
| `APPEND` | `A B C N` | append `N` bytes from `R[B]` to the array at `R[A]`. ownership transfer is a compiler contract. |
| `ARRAY_SWAP` | `A B C` | swap the elements at indices `R[B]` and `R[C]` in `R[A]` |
| `ARRAY_BORROW` | `A B` | reserved legacy opcode; no compiler-generated borrow guards |
| `GETINDEX` | `A B C` | `R[A] = arr(R[B])[R[C]]`; `C` is an `int32` index, bounds-checked |
| `SETINDEX` | `A B C` | `arr(R[A])[R[B]] = R[C]`; `B` is an `int32` index, bounds-checked |
| `ARRAY_POP` | `A B` | `R[B] = pop(arr(R[A]))`; heap arrays only |
| `ARRAY_INSERT` | `A B C` | insert `R[C]` into `arr(R[A])` at `int32` index `R[B]` |
| `ARRAY_REMOVE` | `A B C` | `R[C] = remove(arr(R[A]), int32 index R[B])` |
| `ARRAY_FIXED` | `A` | mark `arr(R[A])` fixed: it can no longer be resized |
| `CALL` | `A B C N` | call `R[A]` with `B` arguments; `C` and `N` reserved |
| `CALLNATIVE` | `A B C N` | call native `B`; `C` is the argument block size, `N` = ownership of the result |
| `RETURN` | `A B N` | return `B` bytes from `R[A]`; `N` = the result is tagged |
| `CONV` | `A B C N` | convert `R[B]` from kind `C` to kind `N` |
| `GETUPVAL` | `A B C` | copy `C` bytes from the current closure's upvalue `B` to `R[A]` |
| `CLOSURE` | `A B C N` | `R[A] = closure(K[B].fn)`, captures copied from `R[C..]`; `N` reserved |

`R(i)` denotes the bytes at `stack + base + i`. Tagged operations read those
bytes as a pointer to an `Obj`; packed operations read them as the kind's C
type.

## 3. Frames and calls

A frame is one executing function:

```c
typedef struct {
    Function *fn;
    Closure  *closure;   /* captured state when executing a closure; else NULL */
    uint32_t  ip;
    size_t    base;      /* byte offset of R[0] */
    size_t    ret_base;  /* caller's byte offset for results */
} Frame;
```

Registers are not fixed slots: the compiler allocates each value a byte offset
and a size, and `Function.frame_size` is the high-water mark of the frame.

**Calling convention.** The caller lays out

```
R[a]        the callee (a function or closure pointer, 8 bytes)
R[a+8..]    the arguments, back to back, each sized by the callee's parameter type
```

then executes `CALL a argc`. The VM pushes a frame with `base = caller_base + a +
8` and `ret_base = caller_base + a`, so the callee's parameters are already in
place as its first registers. `RETURN A B` copies `B` bytes from `R[A]` to
`ret_base` — the result lands where the callee value was — and pops the frame.

**Closures.** A function literal that references an enclosing local is compiled
as a closure body. The compiler gives each captured value a byte range in
`Function.up_off`/`up_size`; `CLOSURE A B C` allocates a `Closure`
(`{ fn, up_total, up }`) and copies the captured values from `R[C..]` according
to those tables, so the copy is offset-for-offset. `Frame.closure` points at the
running closure, and `GETUPVAL A B C` copies `C` bytes from `closure->up +
fn->up_off[B]` into `R[A]`.

Captures are **by value and read-only**: the compiler rejects assigning to a
captured name, and mutable state is shared by capturing a reference value (an
object or array) and mutating that. A closure is a heap value; `free`
releases the closure and recursively destroys explicit owning captures. Default
heap captures are references; inline captures copy.

The stack starts at `VM_STACK_INIT` (4096 bytes) and doubles as needed; at most
`VM_FRAMES_MAX` (256) frames may be active.

### Static cleanup

The compiler emits typed destruction at lexical exits and expression boundaries.
`DROP_TYPED` destroys an unconditional root; `DROP_IF` tests a local cleanup
flag. Ordinary scalar loops emit neither scope instructions nor cleanup records.
There is no VM scope pool, allocation owner list, child graph or runtime adoption.

Functions reference a shared `DropSchema` describing owning fields, array elements
and closure captures. `STORE_DROP` metadata at a store describes destruction of
the replaced slot. Extraction instructions clear the source field/index/global.
Function cleanup tables record instruction intervals and optional local flags;
on an error the VM destroys roots live in each frame before unwinding it. Owning
arguments are also released if entering a compiled call fails. Native move
parameters implement their own declared contract.

The 8-byte object header contains only kind, flags and payload size. Schema
retention belongs to program/VM/host lifetime, not individual allocations. Script
arena selection is disabled pending a new static lifetime optimization. Reserved
legacy ownership opcodes have no authority and are not emitted.

See [memory](memory.md) for language and host lifetime rules. Earlier versions
are preserved on `archive/borrow-checker` and `archive/runtime-ownership`.

## 4. Globals

Globals live in a separate byte-addressed block (`VM.globals`), sized by
`global_size`. The type checker assigns every global and every static member a
byte offset after checking (`assign_global_slots` in `src/compiler/sema.c`), so
`GETGLOBAL`/`SETGLOBAL` are plain sized copies. A value global whose type carries
static members (`io = {}` with `io::write`) owns their storage too.

## 5. The constant pool

Each `Function` owns a pool of `Const` constants (`function_add_const`): a kind
(`CONST_INT`, `CONST_FLOAT`, `CONST_STRING`, `CONST_FUNC`) plus its payload.
`LOADK` writes a tagged constant's pointer as it is, or unboxes a packed
constant (an `int` or `float` literal) into a raw register.

## 6. The native boundary

Natives have a uniform signature:

```c
typedef void (*NativeFn)(void *args, void *result);
```

`args` points at a block laid out the way a C struct would be — each argument at
its natural alignment, in declaration order — and the native writes its result
through `result`. A tagged argument is a pointer to its `Obj` (`null` is NULL);
a packed argument is its raw bytes, so nothing is boxed. The compiler lays the
block out from the `extern` signature, which is also what `native_add`
registers, so the two cannot drift. `CALLNATIVE a native argc` passes `R[a]` as
the block and the result lands at `R[a]`.

## 7. Objects and fields

`{}` objects store their fields C-aligned (see `docs/obj.md`): the header and
the field bytes are one allocation, and the compiler lays each field out at
its natural alignment, so `GETFIELD` and `SETFIELD` are plain `memcpy`s — a
packed field is inline, a tagged field is a pointer.
`String`'s intrinsic fields are special-cased in the VM: field `0` is a
`byte[]` view over its bytes, field `1` is its length (and an array's field `0`
is its length).

## 8. Comparisons and truthiness

Comparisons (`==`, `!=`, `<`, `>`, `<=`, `>=`) and logical operators have type
`bool`. Comparison and `NOT` opcodes retain their internal int32 0/1 results;
codegen stages those four bytes before converting to the one-byte bool result.
`KIND_BOOL` loads and conversions normalize to 0/1. Float-to-bool conversions
test nonzero before truncation, including NaN and infinity.
`TEST` reads the operand's kind: numeric zero is false, and a tagged value is
true unless it is `NULL`. Integer conditions remain supported.

## 9. Invariants

- The stack is not zeroed; generated code writes a register before reading it.
- `CALL`'s `C` operand is reserved (the VM ignores it).
- `Function.param_count` is informational; the caller lays out arguments from the
  callee's function type.
- Owning slots have known concrete destruction layouts; references never
  contribute recursive cleanup.
- Cleanup intervals include only initialized roots and exclude completed handoffs.
- The programmer keeps references valid and avoids owning cycles.

## 10. Images

A program image is an owned, serialized artifact defined in `bytecode/`.
`oby --compile` writes one; `oby-run` loads it without compiler code. `--bundle`
appends an image to the runtime-only runner. The format is **34**, with named
destruction schemas, cleanup tables and a native import manifest.

The image reader checks structural metadata and import-table integrity without
consulting native implementations. `CALLNATIVE` indexes the artifact's own import
table. `vm_init` receives a `NativeHost`, which resolves declarations by name and
signature before execution. The VM stores resolved functions separately from the
artifact; runtime registry order does not affect bytecode operands.

See [backends](backends.md) for the format, ownership, embedding and distribution
contracts. The VM library builds without frontend, backend or standard host code.

## Not yet

- **NaN-boxing** — tagged values are pointers; packing a tag into the pointer
  itself is a separate step.
- **GC** — heap values use automatic ownership cleanup or explicit manual lifetimes.
- **Superinstructions**, **inline caching**.
- **Dynamic object member-add overflow** — a member added after a value of that
  type was created has no slot in the older value.

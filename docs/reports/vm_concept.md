# VM Concept: A Portable ISA and a Load-Time Specializing Engine

**Date:** 2026-10-15
**Scope:** the VM rework scheduled in `plans/vm_rework.md`. This document is the
design that plan implements; it supersedes the architecture sketch in
`docs/reports/vm_rework_research.md` §7 (the technique survey there stands, the
engine shape changes).
**Inputs:** `docs/reports/vm_rework_research.md` (coupling, techniques),
`docs/reports/vm_optimization.md` (superseded; kept for history).
**Status:** Design — for review before the plan's phases are adjusted.

---

## 1. The concept

OBY's bytecode is **statically typed**: every instruction already carries the
kind and size of every operand, decided by the compiler. The VM today throws
that information away and re-derives it at run time — a `switch (kind)` inside
the opcode switch, a `memcpy` with a size the compiler knew, a `switch (n)` for
copies. The rework's central idea is to **move that derivation to load time**:

> **Two levels.** A *portable ISA* (P-ISA) is what the compiler emits, what
> images carry, and what the docs specify. A **linker** in the VM turns each
> function's P-ISA into an *execution form* (X-form): one 8-byte record per
> instruction, where the opcode is a **specialized handler** (op × kind × size)
> and the operands are pre-extracted. The interpreter runs the X-form with
> cached state and no sub-switches.

The compiler does not change for this: it keeps emitting the same instructions.
The image format does not change for this: it carries the P-ISA. The
specialization is a VM-side, per-run, per-function pass — the trick a template
interpreter plays, applied to a static bytecode.

```mermaid
graph TD
    S[source .oby] --> F[frontend: lexer, parser, sema]
    F --> C[codegen]
    C --> P[P-ISA: portable bytecode]
    P --> I[image v2 / bundle]
    I --> L[linker: specialize + validate]
    P --> L
    L --> X[X-form: handler + operands]
    X --> V[interpreter core]
```

Three costs fall out of this shape:

1. **Dispatch overhead** → cached state (`ip`, `code`, `consts`, `base` in
   locals) plus a dense handler dispatch.
2. **The second dispatch inside opcodes** → gone: the handler *is* the kind.
3. **Runtime-sized `memcpy`** → gone: the handler *is* the size.

Two things become possible that today's shape cannot afford:

- a handler set of ~300 without spending 8-bit opcode space (the P-ISA stays
  ~70 opcodes, so the ISA remains readable and the image compact);
- a JIT hook: the X-form is exactly the input a copy-and-patch JIT wants (§9).

The rest of this document is the contract (§2), why two levels is the right
answer for this language (§3), the two levels themselves (§4, §5), the engine
around them (§6–§8), the big options (§9), and how the work is staged and
validated (§10–§12).

---

## 2. What the language asks of the VM

The VM's job is fixed by the language and by what the compiler already bakes
into instructions. Nothing in this rework changes that contract.

| Contract | Shape | Where it lives |
|---|---|---|
| Values | tagged: 16-byte `Value` (null, bool, int, float, String, Array, Function, Closure, Obj); packed: raw bytes (1/4/8, user `N×base`) | `core/value.h`, `docs/vm.md` §1 |
| Registers | byte offsets from the frame base; `frame_size` is the high-water mark | `codegen.c` `reg_alloc` |
| Globals | one byte block, offsets assigned by sema | `docs/vm.md` §4 |
| Calls | `R[A]` callee, `R[A+16..]` args, `base = caller_base + A + 16`, `ret_base = caller_base + A`, `RETURN A B` copies `B` bytes | `docs/vm.md` §3 |
| Closures | by value; `up_off`/`up_size` layout; `CLOSURE`/`GETUPVAL` | `docs/vm.md` §3 |
| Objects | byte-tight fields; `GETFIELD`/`SETFIELD` are sized copies | `docs/obj.md` |
| Arrays | element size in the `Array`; `GETINDEX`/`SETINDEX` are sized copies | `docs/array.md` |
| Natives | `Value (*)(Value *args, int argc)`, 16-byte slots, result in `R[A]` | `docs/vm.md` §6 |
| Images | build-coupled; native fingerprint; version-checked | `docs/vm.md` §10 |

The workload, from the prelude, examples and tests (research §3):

| Workload | Shape | What dominates |
|---|---|---|
| Games (`examples/games/*`) | per-frame loop: `Input::poll`, key checks, `tick`, terminal draw | loop control, method/field access, native calls with small int args, array indexing, small objects, packed `vec2i` |
| IO/scripts | strings, files, JSON, sockets | string building/allocation, `read_*` calls |
| Startup | CLI run, bundles | compile once, image load, then the loop above |

So the engine optimizes, in order: **branch/loop dispatch, calls and native
calls, array/field access, startup** — and coordinates with the heap work for
string-heavy code. Latency matters more than throughput (frame times,
interactive), so predictable execution and no GC pauses are requirements.

**Frozen for this rework** (a phase that needs to break one stops and asks):
parser/AST/lexer/sema/diag/frontend get zero edits; the native ABI stays
`Value (*)(Value*, int)`; `Value` stays 16 bytes (NaN-boxing is issue 04, a
later plan); the prelude is untouched; behavior is the spec (the `.oby` goldens
and the C tests pass at every phase); images are build-coupled, so ISA v2 bumps
`IMAGE_VERSION` to 2 and old bundles are refused, not migrated.

---

## 3. Why two levels

### 3.1 The insight

The compiler knows, at every emit site, the exact kind and size of every
operand: `kind_of(type)` for arithmetic, `type_size(type)` for copies, the
field offset for member access, the element size for indexing. It writes that
knowledge into the instruction's `N` field — and the VM then re-derives it per
execution with a sub-switch or a `memcpy` size argument. For a loop body that
runs a million times, the same static fact is re-derived a million times.

The linker derives it once per function activation, not once per execution.

### 3.2 Why not kind-indexed opcodes

The research report's §5.4 option 2 — spend opcode space on kind-specialized
opcodes — runs out of room. The 8-bit opcode field has 57 used and ~199 free.
Full kind-indexing needs far more:

| Family | Opcodes today | Kind-indexed |
|---|---|---|
| int arithmetic (`ADD`..`MOD`) | 5 | 5 × 5 kinds = 25 |
| float arithmetic | 4 | 4 × 2 = 8 |
| comparisons | 6 | 6 × 7 = 42 |
| bitwise + shifts + `NEG`/`BNOT` | 9 | ~45 |
| sized copies (`MOVEN`, fields, elements, globals) | 8 | 8 × 6 sizes = 48 |
| fused compare-branches | 0 | 6 × 7 = 42 |

That is ~210 new opcodes for the hot families alone, before `CONV`, `BOX` and
the rest — it does not fit, and every addition is a permanent ISA commitment
that codegen, the image, the disassembler and the docs must carry. The linker
gets the same effect with **zero** opcode-space cost and **zero** compiler
changes: the P-ISA stays small, the handler set is an engine detail.

### 3.3 Why not just a bigger switch

Keeping the sub-switches (the plan's Phase 2 baseline) is the honest
alternative: cached state and size-switched copies already remove most of the
`memcpy` cost, and a `switch (kind)` over a small dense range is a jump table
the branch predictor handles well. The linker's marginal win is the removal of
that indirect branch per op plus the pre-extracted operands.

**The linker must earn its place by measurement.** The gate: ≥10% over the
Phase 2 core on the arithmetic and array benches, or the linker is dropped and
the sub-switches stay (the P-ISA v2 and the core rewrite stand alone). This is
why the linker is its own phase (§11, Phase 3), not folded into the core.

### 3.4 What the linker is not

It is not an optimizer. It does not reorder, allocate registers, or fuse
across instructions that need liveness (that is codegen's job, where the
temporary's death is known by construction). Its job is mechanical:
specialize, pre-extract, validate. The one class of peephole it may do is the
provably safe local kind (`TEST; JMP` → `JMPF`, jump threading), and even that
can live in `byteopt.c` instead.

---

## 4. The portable ISA (P-ISA v2)

### 4.1 Shape

Keep 64-bit fixed-width instructions. Byte-addressed registers need 16-bit
offsets, so 32-bit instructions cannot hold two offsets plus an opcode; code
size is not the bottleneck at script scale (research §7). What changes is that
the operand layout becomes **per-opcode** instead of universal `A B C N`:

| Format | Layout | Used by |
|---|---|---|
| `ABC` | `op:8 \| A:16 \| B:16 \| C:16 \| N:8` | arithmetic, comparisons, fields, arrays |
| `ABx` | `op:8 \| A:16 \| Bx:32 \| N:8` | `LOADK`, `GETGLOBAL`, `SETGLOBAL`, `NEWOBJ` |
| `AB` | `op:8 \| A:16 \| B:16` | `MOVE`, `ZERO`, `RETURN` |
| `A` | `op:8 \| A:16` | `LOADNIL`, `ARRAY_FIXED`, `HALT` |
| `AsBx` | `op:8 \| A:16 \| sBx:16 \| N:8` | `JMPF` |
| `ABsBx` | `op:8 \| A:16 \| B:16 \| sBx:16 \| N:8` | `LT_JMPF` … `GE_JMPF` |
| `ABI` | `op:8 \| A:16 \| B:16 \| imm:16 \| N:8` | `ADD_IMM` |
| `AI` | `op:8 \| A:16 \| imm:16 \| N:8` | `LOADI8` |
| `AK` | `op:8 \| A:16 \| K:16 \| argc:8` | `CALLK` |
| `AN` | `op:8 \| A:16 \| native:16 \| argc:8` | `CALLNATIVE` |

The **opcode table is the single source of truth**: one X-macro list defines
the enum, the names (disassembler, debug), the operand format, and the operand
roles (which fields are registers, immediates, constants, jump offsets). Codegen
emits through typed helpers (`bc_emit_abc`, `bc_emit_abx`, `bc_patch_jump`)
instead of raw `INSTR_*` bit-building; `INSTR_*` becomes internal to the
bytecode module. The disassembler, the linker and the docs table are generated
or checked against the same list, so they cannot drift.

### 4.2 The opcode set

The existing 57 opcodes stay (all 57 are emitted by codegen today; 90 `emit()`
sites). The additions, each justified by the histogram and each with a disasm
golden:

| Opcode | Replaces | Why |
|---|---|---|
| `JMPF A, sBx, N` | `TEST; JMP` | one dispatch instead of two on every `if`/`while`/`for` guard |
| `{EQ,NE,LT,GT,LE,GE}_JMPF A, B, sBx, N` | `CMP t; TEST t; JMP` | the loop example drops from 9 dispatches to 3 |
| `EQPACKED_JMPF A, B, sBx, N` | `EQPACKED t; TEST t; JMP` | switch over packed values |
| `INC A, N` | `MOVEN t,x; LOADK k,1; ADD x,t,k` | every `i += 1` step |
| `ADD_IMM A, B, imm, N` | `LOADK k,imm; ADD x,a,k` | `i += k` with a constant |
| `LOADI8 A, imm, N` | `LOADK k,small` | booleans, `and`/`or` results, small literals; no pool entry |
| `CALLK A, K, argc` | `LOADK callee; CALL` | direct calls: no callee value, no tag check, args start at `R[A]` |
| `OP_COLLECT` | — | the frame pool's collect point (`plans/frame_pool.md`) |

Candidates, gated on the histogram (not commitments):

- `CALLM A, field, argc` — call the method stored at `R[A].field` with the
  receiver already in `R[A]` as argument 0. Saves the `GETFIELD` that loads the
  method value; method calls are the game workload's hot path.
- `CALLNATIVEK A, Bx` — a native call whose argument/result kinds live in a
  constant-pool descriptor, so the `BOX`/`UNBOX` dispatches around a native
  call disappear. The boxing work itself remains (the ABI sees `Value`s).

`CALLK` needs the callee to be a statically known function (a global function,
a static method, a prelude function). Closures, function-typed values and
methods read from members keep `CALL`.

### 4.3 Worked example

`for (local i = 0; i < n; i += 1) {}` today (research §5.3):

```
MOVEN  cond_tmp, i
MOVEN  r_tmp, n
LT     cond, cond_tmp, r_tmp
TEST   cond
JMP    body
MOVEN  l, i
LOADK  k1, 1
ADD    i, l, k1
JMP    cond
```

P-ISA v2, with the fused forms:

```
LT_JMPF i, n, ->exit
INC     i
JMP     ->cond
```

X-form, after the linker:

```
{H_LT_JMPF_I32, i, n, exit}
{H_INC_I32,     i, 0, 0}
{H_JMP,         0, cond, 0}
```

Three dispatches per iteration, no copies, no sub-switches.

### 4.4 Guard, don't truncate

`INSTR_ABC` masks A/B/C to 16 bits and nothing checks `frame_size ≤ 0xFFFF`
today — a silently truncating latent bug. Codegen gains an operand-width guard:
every encoded operand is checked against its field, and a too-large frame or
offset becomes a diagnostic, not a wrong program. Fused branches use 16-bit
jump offsets (±32K instructions); codegen falls back to the unfused form when a
jump does not fit.

---

## 5. The X-form and the linker

### 5.1 The record

```c
typedef struct {
    uint16_t op;   /* specialized handler id */
    uint16_t a, b, c;
} XIns;            /* 8 bytes, one per P-ISA instruction */
```

- The handler id encodes op × kind × size: `H_ADD_INT_I64`, `H_MOVEN_16`,
  `H_GETFIELD_4`, `H_LT_JMPF_I32`, `H_CALLK`, …
- 32-bit operands (constant/global indices, `Bx`) live in `b | (c << 16)`.
- Kind and size are folded into `op` for the common cases. The rare cases
  (user-packed sizes like 12 or 24) use a **wide** handler that consumes a
  second record carrying the size; the handler advances `ip` by two. The
  common case stays 8 bytes.
- The X-form is 1:1 with the P-ISA for the common cases (no compaction in v1),
  so jump offsets are unchanged and the linker is a linear pass; only the wide
  cases take a second record.

The X-form is a separate array, not an in-place rewrite: the P-ISA stays intact
for the disassembler, the image writer and debugging. Cost: +8 bytes per
instruction, allocated per function on first call.

### 5.2 The linker

Runs **lazily, per function, on first call** (one predictable branch per call),
so startup only links what runs. For each P-ISA instruction:

1. **Decode** per the opcode table's format.
2. **Map** (op, kind, size) to a handler id.
3. **Validate**: register offset + size ≤ `frame_size`; jump targets in range;
   constant, native and function indices in range; sizes sane; opcode known.
   This turns "the VM trusts the compiler" into "the VM verifies once" — the
   contract becomes checkable, and a malformed image fails with a message
   instead of an out-of-bounds access.
4. **Write** the X-form record (and a second record for wide cases).

The linker is also the **JIT hook**: a compiled function is the same X-form
translated to machine code (§9.1).

### 5.3 The handler set

Roughly 300 handlers, ~60 of them hot. The families:

| Family | Specialized by | Handlers |
|---|---|---|
| `LOADK` | kind | 8 |
| `MOVE`/`MOVEN` | size (1,2,4,8,12,16,wide) | 7 |
| `GETGLOBAL`/`SETGLOBAL`/`GETUPVAL` | size | 5 each |
| int arithmetic (`ADD`..`MOD`) | kind (byte, i32, u32, i64, u64) | 25 |
| float arithmetic | kind (f32, f64) | 8 |
| `NEG`, `BNOT` | kind | 7, 5 |
| bitwise, shifts | kind | 15, 15 |
| comparisons (`EQ`..`GE`) | kind | 42 |
| `EQPACKED`/`NEPACKED` | size | 10 |
| `NOT` | kind | 8 |
| `TEST`/`JMPF` | kind | 16 |
| `CMP_JMPF` | kind × 6 | 42 |
| `EQPACKED_JMPF` | size | 5 |
| `GETFIELD`/`SETFIELD` | size | 5 each |
| `APPEND`/`GETINDEX`/`SETINDEX` | size | 5 each |
| `CONV` | from × to | ~20 |
| `BOX`/`UNBOX` | kind | 7 each |
| calls, objects, arrays, control | — | ~20 |

The handlers are written once per family and instantiated per kind/size by
macro, so the set stays maintainable and the opcode table drives both the
linker's mapping and the handler ids. Cold combinations may share a generic
handler that sub-switches — the point is that the *hot* ones do not.

### 5.4 Dispatch

Start with the portable `switch` over the dense 16-bit handler id (GCC emits a
jump table). Spike computed goto (`goto *table[op]`) as a measured option: it
lets each handler carry its own indirect branch, which the branch predictor
handles better, but it is a GNU extension and the build is `-std=c11 -pedantic
-Werror`. Options if the delta matters: build `vm.c` as `gnu11` (documented),
use `__extension__`, or keep the switch. Decide by measurement; record the
decision in `docs/bytecode.md`.

---

## 6. The interpreter core

**State.** The interpreter caches `ip` (`XIns *`), `code`, `consts`, `base`
(`uint8_t *`) and `stack` in locals, and syncs them only when the frame changes
(`CALL`/`RETURN`) or when `stack_ensure` moves the stack. `Frame` keeps `ip` as
a pointer (the X-form never moves) and `base` as an offset (the stack buffer
can move on growth). This is the cheapest large win and is visible immediately
in wall time.

**Frames and calls.** Keep the frame model: a static `frames[256]` array, the
byte-addressed stack, `base = caller_base + A + 16` for `CALL`, and
`base = caller_base + A` for `CALLK` (no callee slot; args start at `R[A]`).
`RETURN A B` copies `B` bytes to `ret_base`. `stack_ensure` stays one compare.

**Errors.** The same messages and exit codes as today, on cold paths
(`__builtin_expect`/`cold`), so the hot path has no error formatting.

**Host interface.** `vm_init` receives a native table (call + name lookup)
instead of reaching for the process-global registry. Default wiring keeps
current behavior; the VM becomes testable standalone in C without touching
`src/native/*`.

---

## 7. The compiler side

The compiler infrastructure barely moves. The only compiler file in scope is
`src/compiler/codegen.c`, plus a new conservative pass:

- **Emission through typed helpers** (mechanical): `bc_emit_*` instead of
  `INSTR_*`; the operand-width guard.
- **Fused forms at the sites where liveness is known** (~10 sites):
  `jump_unless` (`if`/`for`/`while`/switch guards) emits `JMPF`; a
  comparison-fed branch emits `CMP_JMPF`; loop steps emit `INC`/`ADD_IMM`;
  `and`/`or` emit `LOADI8`; direct calls emit `CALLK`.
- **`byteopt.c`** (new, depends only on the bytecode headers): conservative
  peepholes over each `Function` — `TEST; JMP` → `JMPF`, jump threading,
  removal of nothing that could be live. Called at the end of `codegen_run`.

Zero edits: lexer, parser, AST, sema, type, diag, frontend, the native ABI, the
prelude, `Value`. No new sema analysis is required; a future inliner or escape
analysis would need it, and that is out of scope.

---

## 8. Memory

- **Stack**: keep the growable byte buffer and `stack_ensure`; refresh cached
  pointers after a move. A fixed reserve (one `malloc`, no moves) is a later
  simplification if measurement shows the moves matter — after warmup they are
  rare.
- **Frames**: keep the static array; `VM_FRAMES_MAX` stays the depth cap.
- **Globals**: unchanged.
- **Frame pool**: `OP_COLLECT` is a handler like any other; the pool's locked
  decisions (`plans/frame_pool.md`) are the source of truth. Sequence it as
  Phase 5, or rebase if it lands first.
- **Arena (issue 13)**: the allocation boundary stays behind the VM's
  create/free helpers so the bump arena can slot in without another engine
  change.

---

## 9. The big options

### 9.1 Copy-and-patch JIT — the huge one

The single biggest available win (3–10× on hot code), and OBY is unusually
well suited to it:

- **Static typing means no speculation.** Every instruction's kinds and sizes
  are known; a translation needs no type guards, no inline caches, no deopt.
  The only checks are the runtime errors the VM already has (array bounds,
  division by zero, shift counts, member access on non-objects), which become
  conditional branches to a cold error path.
- **The X-form is the stencil index.** Each specialized handler maps to one
  pre-compiled machine-code stencil; compiling a function is copying the
  stencils, patching operands (register offsets, constants, jump targets) and
  running.
- **Tiering without deopt.** Count calls/back-edges; when a function crosses a
  threshold, compile it. Compiled and interpreted functions call each other
  freely because the translation is exact.

Cost: the stencil tooling (compile a stencil file at build time, extract the
code bytes, embed them), executable memory (`mmap`/`VirtualAlloc` +
`FlushInstructionCache`), x86-64 and AArch64 stencils, and debugging without
symbols. Realistically a multi-week project with real platform risk.

**Gate:** only after the interpreter is optimal and measured; only if the
benchmarks show the interpreter is the bottleneck. It is a separate plan, not a
phase of this rework.

### 9.2 NaN-boxing

Halves tagged values from 16 to 8 bytes: less stack traffic, denser object
fields, better cache use. Blast radius is wide — `core/value.h`, every native
(they read `v.as.x`), the compiler's `VSLOT`/`type_size` (mechanical), image
constants, `values_equal`/`truthy`. The plan defers it (issue 04), and this
design agrees: the byte-addressed model already avoids boxing for packed types,
which is where the game workload lives. Revisit once the ISA is fast, with a
measured profile.

### 9.3 Prelinked images

The image could carry the X-form to skip the link pass at startup. It couples
the image to the VM's handler numbering (images are already build-coupled, so a
version bump covers it) and complicates the format. The link pass is O(code)
and lazy; measure startup before doing it. Not in this rework.

### 9.4 Startup

The CLI run recompiles the prelude every time; bundles do not. A prelude image
cache would cut CLI startup, but it is a compiler/build feature, not a VM
concept — noted here so the rework's startup numbers are read in context.

---

## 10. Measurement and validation

Build the harness first (Phase 0); every later decision is profile-driven.

- **Benchmarks**: `loop`, `arith`, `array`, `calls`, `strings`, `game_loop`,
  `json`, `packed` — the shapes the workload table names.
- **Runner**: build `-O2`, warm up, N runs, report best/median wall ms; the
  same for a `--bundle` run to track startup.
- **`-DVM_STATS`**: per-handler execution counts printed at exit. Opcode and
  handler counts are the stable, machine-independent signal; wall time
  corroborates.
- **Differential testing**: during Phase 3, a `-DVM_NO_LINK` build runs the
  P-ISA through the generic path; the same program must produce identical
  output through the X-form. The reference path is deleted when the linker is
  proven.
- **Disassembler goldens**: `-disasm` listings make codegen changes reviewable
  and pin the fused forms.
- **The suite**: all `.oby` goldens and C tests pass at every phase (162 `.oby`
  + 21 C as of this writing — the research report's 156/19 is out of date).

**Acceptance**: no test regressions; no benchmark regression; a recorded median
speedup (target ≥1.5× on `loop`/`calls`/`array`, measured, not assumed); the
opcode-count reductions recorded per bench; bundles rebuilt and run; image v1
refused with a clear message.

---

## 11. Phases

Each phase is independently shippable and keeps the suite green.

| Phase | Work | ISA | Codegen |
|---|---|---|---|
| 0 | Baseline + harness (`benchmarks/`, runner, `-DVM_STATS`, recorded numbers) | — | — |
| 1 | Bytecode module + tooling: `bytecode.h` (X-macro table, formats, helpers, names), `disasm.c`, `-disasm`, `docs/bytecode.md` skeleton, tests | same | helpers only |
| 2 | Interpreter core: cached state, size-switched copies, dispatch spike, host native table | same | none |
| 3 | Linker + X-form: specialization, validation, safe peepholes, `-DVM_NO_LINK` reference, measure the gate | same | none |
| 4 | P-ISA v2: fused opcodes, `CALLK`, `LOADI8`, `INC`/`ADD_IMM`, width guard; codegen emission; `byteopt`; image v2; disasm goldens | v2 | fused sites |
| 5 | Memory: frame pool `OP_COLLECT`, arena hooks | v2 | pool flags |
| 6 | Docs and cleanup: `docs/bytecode.md` final, `docs/vm.md` rewritten, `docs/compiler.md` §5, backlog reshaped | v2 | — |
| 7 | *(optional, gated)* JIT tier: stencils, tier-up, platform support — a separate plan | v2 | none |

The order matters: the engine is proven on the existing, well-tested ISA
(Phases 2–3) before the ISA grows (Phase 4), so a regression has one cause.

---

## 12. Risks

| Risk | Mitigation |
|---|---|
| The linker is a new component with miscompile risk | 1:1 mapping (no compaction), validation, disasm goldens, `-DVM_NO_LINK` differential testing, full suite |
| The linker's win does not justify its complexity | Explicit gate (≥10% over Phase 2 on `arith`/`array`); drop it and keep the sub-switches if not met |
| Computed goto vs `-pedantic -Werror` | Spike in Phase 2; `gnu11` for `vm.c`, `__extension__`, or keep the switch; decide by measurement |
| Handler-set explosion | Cap it; cold kinds/sizes share a generic handler; each dedicated handler needs a histogram row |
| Codegen churn breaks behavior | Fused forms land additively; old opcodes removed only when unused; disasm goldens + full suite per phase |
| 16-bit operand ceiling | Width guard in Phase 4 (diagnostic, not truncation); fused branches fall back to the unfused form |
| Image v1 breakage | Expected (build-coupled); version bump + tests updated deliberately; bundles rebuilt |
| Frame pool collides with the rewrite | Explicit sequencing (Phase 5); the pool plan is the source of truth |
| Benchmark noise | Handler/opcode counts as the primary signal; wall time corroborates |
| Scope creep (JIT, NaN-boxing, GC) | Out of scope by §2; each has a named follow-up issue and a gate |

---

## 13. What this changes in the plan

`plans/vm_rework.md` was updated alongside this document:

- The linker is its own phase (Phase 3) between the interpreter core (Phase 2)
  and ISA v2 (Phase 4), with the measurement gate; the later phases renumber
  (memory is Phase 5, docs Phase 6).
- The plan's "size-specialized copies only if the profile asks" is subsumed:
  the linker specializes sizes for free, so the VM-side `switch (n)` is only a
  Phase 2 stopgap.
- The plan's "kind-indexed opcodes for hot families" is dropped in favor of
  the linker's handler set; opcode space is spent only on the fused forms.
- `docs/bytecode.md` documents both levels: the P-ISA (the contract) and the
  X-form (the engine's private form, not serialized).

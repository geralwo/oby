# VM Rework Research: A Standalone Bytecode VM for OBY

**Date:** 2026-10-14
**Scope:** the boundary between the compiler and the VM, and the techniques available
for a VM rework optimized for OBY's script workload. Companion plan:
`plans/vm_rework.md`.
**Status:** Research (informs the scheduled plan)

---

## 1. Summary

The instruction set and the interpreter work, and the design (register-based,
statically typed, byte-addressed, packed values inline) is the right one for the
language. The cost is in three places that a rework can remove without touching
the language or the frontend:

1. **Dispatch overhead per instruction** — the interpreter reloads
   `f->fn->code`, `f->ip` (and *stores* `ip` every instruction), and
   `vm->stack + f->base` from memory; branch and comparison sequences take
   several instructions where one would do.
2. **A second dispatch inside opcodes** — arithmetic/comparison handlers
   `switch (kind)` after the opcode switch.
3. **Runtime-sized copies through `memcpy`** — `MOVEN`, `GETFIELD`, `SETFIELD`,
   `GETINDEX`, `SETINDEX`, `APPEND` all call libc `memcpy` with a size that the
   compiler knew statically.

The coupling is **narrow at the header level and wide at the contract level**:
the parser, AST and lexer have zero VM knowledge; sema has none either; codegen
includes exactly one VM header (`vm/opcode.h`) plus `vm/function.h` via its own
header; the VM includes zero compiler headers. But every opcode's semantics and
the calling convention are shared contract, documented in prose
(`docs/vm.md`). A rework is therefore mostly a *codegen + VM + image* change,
with the contract made explicit in a bytecode spec.

Recommendation: rework the VM around a documented ISA v2, a bytecode module
(encoder + disassembler + a conservative optimizer), an interpreter core with
cached state and fused branches, and a benchmark harness that drives every
decision. Parser/AST/sema get **zero edits**; the native ABI stays frozen.

---

## 2. The VM today

- ~1,000 lines (`src/vm/vm.c`), one `for(;;)` switch over 64-bit instructions
  (`op:8 | A:16 | B:16 | C:16 | N:8`), 57 opcodes (`include/vm/opcode.h`).
- Byte-addressed registers; tagged values are 16-byte `Value`s, packed values
  raw bytes; kinds in `N` keep the machine statically typed end to end.
- Frames: static array of 256 in `VM`; frame stack is a byte buffer that doubles
  (`stack_ensure`); call layering `R[A]=callee, R[A+16..]=args`, results back to
  `R[A]` (`docs/vm.md` §3).
- Globals: one byte block, offsets assigned by sema.
- Memory: manual (`object::free`), no GC; the frame-scoped pool is scheduled
  (`plans/frame_pool.md`, issues 12/13/16).
- Images: `vm/image.c`, format version 1, native fingerprint binds to the
  native registry order.

Measured scale: `codegen.c` 1,559 lines with 90 `emit()` sites using 53 distinct
opcodes; `vm.c` 984 lines dispatching all of them.

---

## 3. What the scripts actually need first

The workload profile, from the prelude, examples and tests:

| Workload | Shape | What dominates |
|---|---|---|
| Games (`examples/games/*`) | per-frame loop: `Input::poll`, key checks, `tick`, terminal draw | **loop control**, **method/field access**, **native calls with small int args**, array indexing, small objects |
| Games (state) | arrays and packed types (`vec2i`, `Point`) | `GETINDEX`/`SETINDEX`, packed copies, arithmetic |
| IO/scripts | strings, files, JSON, sockets | string building/allocation (the heap audit), `read_*` calls |
| Startups | CLI run, bundles | compile once; image load; then the loop above |

So the VM rework should optimize, in order: **branch/loop dispatch, calls and
native calls, array/field access, startup** — and coordinate with the heap work
for string-heavy code. Latency matters more than throughput (frame times,
interactive), so predictable execution and no GC pauses are requirements, not
nice-to-haves. That is an argument for the frame-pool/arena path (in flight),
not for a tracing GC in this rework.

---

## 4. How intertwined the compiler and the VM are

### 4.1 Dependency map

| Direction | Header(s) | Notes |
|---|---|---|
| compiler → VM | `vm/opcode.h` (in `codegen.c`), `vm/function.h` (in `codegen.h`) | the only headers |
| compiler → VM | `vm/image.c` writer (bundle CLI, `main.c`) | serialize `Function` |
| VM → compiler | **none** | `vm.c` includes only `vm/*`, `native/native.h`, `core/*` |
| frontend → VM | **none** | lexer/parser/AST/sema never include a VM header |
| natives → VM | **none** | natives use `Value`/`String`/`Array`/`Object` (`core/*`) only |
| runtime → compiler | **none** | `Object`, `Array`, `String` are VM/core types, not compiler types |

The dependency is one-way: **the compiler depends on the VM's program
representation, never the reverse.** `sema.c`'s only runtime-side tie is
resolving `extern` names against the native registry (`native_find`), which is
platform, not VM.

### 4.2 Shared artifacts

| Artifact | Defined in | Compiler side | VM side | Change blast radius |
|---|---|---|---|---|
| `Instruction`, `OpCode`, `ValueKind`, `INSTR_*` | `include/vm/opcode.h` | emits + patches jumps | decodes + dispatches | both, mechanical |
| `Function` (code, consts, frame/up tables) | `include/vm/function.h` | builds via `function_*` | reads it | both, small |
| `Value`/`Closure` (16 B) | `core/value.h` | `VSLOT`, `type_size` for tagged, constants | stack, globals, objects | wide but centralized; **frozen for v2** |
| Image format | `src/vm/image.c` | writer input | loader | both; version-coupled |
| Native ids | `native/native.c` registry | sema/codegen bake ids | `CALLNATIVE` dispatch | **frozen for v2** |
| Calling/frame conventions | prose (`docs/vm.md`) | lays out callee+args, sizes results | executes | the real contract; spec it |
| Type sizes, field offsets, global slots | compiler (`type.c`, `sema.c`) | computes | trusts | compiler-only: the VM is layout-agnostic — keep it that way |

**The VM trusts compiler decisions.** It never sees a `Type`; sizes and kinds
arrive baked into instructions. That is the design's strength and the boundary a
spec should make explicit: *anything the compiler bakes is an ISA invariant; the
VM validates only what it cannot assume* (tags, array bounds, shift counts,
divisors).

### 4.3 Implicit contracts worth writing down

From `docs/vm.md` and the code, the VM and codegen must agree on:

- operand meanings per opcode (offset vs immediate vs kind);
- `TEST` skips exactly one instruction; jumps are relative to the *next* pc;
- calls: `R[A]` callee value, `R[A+16..]` args, `base = caller_base + A + 16`,
  results copied to `ret_base = caller_base + A`, `RETURN A B` copies `B` bytes;
- `Function.frame_size` is a high-water mark over the whole body;
- `up_off`/`up_size` describe capture layout and `OP_CLOSURE` copies
  offset-for-offset;
- `NEWOBJ` operand is *bytes* of field storage; `GETFIELD`/`SETFIELD` are sized
  `memcpy`s at compiler-assigned offsets;
- `EQPACKED`/`NEPACKED` compare `N` raw bytes;
- 16-bit operand ceiling: `INSTR_ABC` **masks** A/B/C to 16 bits and nothing
  checks `frame_size ≤ 0xFFFF` — a silently truncating latent bug today, and a
  spec question for v2 (widen, or emit a diagnostic).

### 4.4 Blast radius of a rework

Touched: `include/vm/*`, `src/vm/*` (interpreter, image), `src/compiler/codegen.c`
(emission), `src/main.c` (a `-disasm` flag), new tests/benchmarks, docs.

Untouched, by design: `src/compiler/{lexer,parser,ast,ast_emit,ast_printer,type,
sema,diag,frontend}.c`, `src/lsp/*`, `src/native/*` (frozen ABI), `src/prelude/*`.

The one compiler-side helper that exists only for the VM is `codegen.c`'s
emission, and even that is one-directional: it consults `Symbol`/`Type` facts it
already has (slots, sizes, kinds, `native_id`, `callee->sym`) and writes
instructions. No new sema analysis is required for the phases proposed here; a
future inliner or escape analysis would need sema/type support, but that is out
of scope.

### 4.5 Verdict

"Intertwined" is the wrong word for the headers and right for the contracts:
**one emitter file and one interpreter file meet at `opcode.h` + `docs/vm.md`.**
The rework's first job is to make that meeting point a real spec (a bytecode
document plus a single opcode table), so the two can evolve independently and a
third consumer (disassembler, optimizer, image) can be added without drift.

---

## 5. Techniques

Effect sizes below are expectations to validate in Phase 0/2, not promises;
none of them changes the language.

### 5.1 Dispatch

- **Computed goto (direct threading).** A jump table of statement labels,
  `goto *table[op]`, removes the compare chain/indirect jump of `switch` and
  lets GCC keep the operation counters in registers. Typical 15–30% on
  branch-heavy bytecode. Cost: a GNU extension, and `compile.sh` uses
  `-pedantic -Werror` — so either wrap the dispatch in `#pragma GCC diagnostic
  ignored "-Wpedantic"` (`__extension__` cannot prefix a `goto`), build `vm.c`
  with `-Wno-pedantic`, or keep the portable `switch`. Decide by measurement in
  Phase 3 (spike both).
- **Opcode ordering / hot first.** With a `switch`, ordering matters little
  (GCC makes a jump table); with computed goto, it is free. Keep as a
  measurement-driven final pass.
- **Profile-guided reordering** (later): order handlers by measured frequency.

### 5.2 Interpreter core (remove per-instruction memory traffic)

Today every instruction does `f->fn->code[f->ip++]` (load `fn`, load `code`,
load `ip`, add, **store `ip`**, load instruction) and recomputes
`vm->stack + f->base + a`. The rewrite caches `ip` (as an
`const Instruction *`), `code`, `consts`, `base` (as `uint8_t *`) and `stack`
in locals, and syncs them only when the frame changes (CALL/RETURN) or when
`stack_ensure` moves the stack. Frame stores `ip`/`base` as offsets/pointers
that survive a stack move (offsets in `Frame`, pointers in locals). This is the
cheapest large win and is visible immediately in wall time.

A second, codegen-side traffic cut: `reg_alloc` already hands out offsets, so
reads that today go `MOVEN temp, local` can often be folded into the consuming
instruction's source operand (the fused ops in §5.3 do this naturally); where
fusion does not apply, emitting the read into the destination that needs it
avoids the copy. Measure MOVEN's share in the histogram before chasing it.

### 5.3 Fused branches (the big instruction-count win)

A counting loop shows the current shape. `for (local i = 0; i < n; i += 1) {}`:

```
MOVEN  cond_tmp, i       ; copy operand
MOVEN  r_tmp, n          ; copy operand
LT     cond, cond_tmp, r_tmp
TEST   cond               ; if truthy skip
JMP    body
MOVEN  l, i               ; step: i += 1
LOADK  k1, 1
ADD    i, l, k1
JMP    cond               ; back edge
```

**9 dispatches per iteration of pure loop control.** With a fused compare-branch
(`LT_JMPF i, n` reads the locals directly, writes nothing), an increment
(`INC i`, or `ADD_IMM i, i, 1`), and the back edge:

```
LT_JMPF i, n              ; branch if !(i < n)
INC     i
JMP     cond
```

**3 dispatches** — a ~3× cut on the dominant pattern of every loop. The copies
disappear because the fused ops take register operands directly and write
nothing (a comparison result never needs materializing if it is only branched
on). Same idea applies to `if (a < b)` (`CMP+TEST+JMP` → one op), switch cases,
and `and`/`or` (currently a straitjacket of `TEST`, `NE` against a loaded zero,
and `LOADK 0/1`).

Catalogue derived from codegen's emit sites:

| Pattern today | Fused form | Where codegen emits it |
|---|---|---|
| `TEST; JMP` | `JMPF A, sBx` (jump if falsy) | `if`, `while`, `for`, switch guards (`jump_unless`) |
| `{EQ,NE,LT,GT,LE,GE} t; TEST t; JMP` | `CMP_JMPF` per family (+kind) | `if` with a comparison, switch cases, ranges |
| `EQPACKED t; TEST t; JMP` | `EQPACKED_JMPF N` | switch over packed |
| `MOVEN t,x; LOADK k,1; ADD x,t,k` | `INC` / `ADD_IMM` | every `i += k` step |
| `LOADK t,0/1` (and/or) | `LOADI8` immediate | and/or/booleans |
| `MOVEN dest,local` before a 2-operand op | operand reads the local directly | comparisons, arithmetic reads |

Note what this implies for the ISA: fused ops need *source-only* operands (a
comparison has no destination), which the current universal A/B/C/N layout can
carry, but the operand-format table (§7) should say so per opcode.

### 5.4 Kill the kind sub-switch (selectively)

Arithmetic handlers `switch (kind)` after the opcode switch (one extra indirect
branch per op). Options, by cost:

1. **Leave it** where it is cold; measure first — the opcode histogram says
   which families matter.
2. **Kind-indexed opcodes for hot families** (e.g. comparisons and int64/int32
   arithmetic): dispatch straight to the right width. Budget: 8-bit opcode space
   has ~200 free slots (57 used); full kind-indexing of every family does not
   fit, so spend it on the profile's top families only.
3. **Two-level computed goto** inside a handler for the rest (no gain over the
   jump table the compiler already makes).

Recommendation: start with 1, land fused branches (5.3) first, then spend
opcode space where the histogram points.

### 5.5 Copies by size, not by `memcpy`

`MOVEN`/`GETFIELD`/`SETFIELD`/`GETINDEX`/`SETINDEX`/`APPEND` call `memcpy` with a
runtime size — a PLT call per access from an interpreter handler whose size was
known at compile time. Two ways out:

- **in the VM:** a small `switch (n)` for 1/4/8/16 with inline loads/stores and
  `memcpy` fallback for user packed aggregates. No ISA change; one predictable
  branch instead of a libc call.
- **in the ISA:** size-specialized opcodes (`GETFIELD8`, `GETINDEX4`, ...) so the
  handler is straight-line code. More opcode space; use where the profile says.

Recommendation: VM-side size switch first (Phase 2), specialize only if
measurement justifies it (Phase 3).

### 5.6 Calls

- **`CALLK` for statically known targets.** `foo(x)`, `foo::bar(x)`,
  prelude functions: today codegen materializes a `VAL_FUNC` into `R[A]` and the
  VM validates the tag on every call. `CALLK Bx, argc` names the function
  constant directly and drops the callee slot, so args start at `R[A]`
  (`base = caller_base + A`). Every call saves a load and the tag check; also
  opens the door to inlining later. Fallback to `CALL` when the callee is not a
  statically known function value (methods read from members, function-typed
  parameters, closures).
- **Keep the frame model.** Static frames array + byte stack is already lean;
  pointer `ip` in `Frame` avoids the index arithmetic. Do **not** put raw
  `base` pointers in `Frame` (the stack moves on growth) — keep offsets there.
- **Keep `stack_ensure`** (one compare) — preallocating 256×max frame would
  trade a compare for megabytes.

### 5.7 Natives

- The ABI (`Value (*)(Value*, int)`, 16-byte slots, result in `R[A]`) is frozen:
  this is what keeps `src/native/*` out of the diff.
- `OP_BOX` per packed argument costs a dispatch per arg (`term_move_to(x, y)` =
  2), and a packed result costs an `UNBOX`. A folded `CALLNATIVE` taking a
  per-call-site descriptor (native id + argc + argument/result kinds, built at
  compile time in the constant pool) replaces both; the small-arity kind-mask
  form is the cheap version. Decide by histogram; games are native-call-heavy,
  so measure.
- `native_find` at codegen time bakes ids; keep that and the image fingerprint.

### 5.8 Memory (coordinate, don't duplicate)

The heap-growth problem (unnamed temporaries) is the scheduled frame pool
(`plans/frame_pool.md`, issue 12) plus the bump arena (issue 13) and
frame-owned locals (issue 16) — all in `vm.c`/`codegen.c`, exactly the files
this rework rewrites. Sequence them: land the pool first if it is ready, or
integrate its `OP_COLLECT` into ISA v2 and land it as a phase (the opcode table
makes adding it mechanical). Do not start a tracing GC here: script needs
(latency, no pauses, small heaps, manual `object::free` semantics) do not
justify it, and precise GC needs stack maps this rework would have to design.
The heap audit (`docs/reports/heap_allocation_audit.md`) covers allocation
counts; the rework should not regress them.

### 5.9 Value representation (later, not now)

NaN-boxing (issue 04) halves `Value` to 8 bytes. It touches `core/value.h`,
every native, objects/arrays/closures, image constants and the compiler's
`type_size`/`VSLOT` — far outside "VM + codegen". Keep 16-byte values in v2;
revisit once the ISA is fast, with a measured profile. The byte-addressed design
already avoids boxing for packed types, which is where NaN-boxing's win mostly
would not come from.

### 5.10 JIT / threaded code (deferred)

Direct threading (5.1) is the cheap end. A template/copy-and-patch JIT needs
stencils per opcode and a platform story (Linux now, Windows eventually); the
bytecode should be optimal first. Note as a long-term option, not a phase.

### 5.11 Startup and images

Image load allocates per function and copies the payload (fine, ~once per run).
ISA v2 bumps `IMAGE_VERSION` to 2; old bundles are refused by the version check
already (images are build-coupled by design — `plans/done/standalone_executable_bundling.md`).
Add nothing else here except keeping the loader strict.

---

## 6. Measurement (build this first)

The harness landed in `plans/vm_optimization.md` Phase 0 (2026-10-15); the
baseline it recorded is §10 below.

- `benchmarks/*.oby`: `loop` (counting/nested), `arith` (int/int64/double/
  bitwise), `array` (index loops, growth, packed elements), `calls` (direct,
  method, closure, recursion), `strings` (interpolation, concat, builder, the
  prelude's search/trim kit), `game_loop` (entity state, movement, all-pairs
  collision — headless), `json` (parse, build, serialize), `packed` (packed
  aggregates in objects and arrays), `startup` (the floor).
- `benchmarks/run.sh` (via `./compile.sh bench [runs] [--bundle]`): build
  `-O2`, warm up, N runs, report the median wall ms per script; `--bundle`
  repeats it on standalone executables to separate startup from compilation.
- `-DVM_STATS` build: per-opcode execution counts (one counter array in the
  interpreter, printed at exit) plus the `MOVEN` breakdown by size. This is the
  profile that decides which fusions and specializations are worth their opcode
  space.
- Wall time is machine-dependent; **opcode counts and instruction counts are
  the stable signal**.

Acceptance for the rework: no test regressions (`bash compile.sh test`, 156
`.oby` + 19 C tests), no benchmark regression, and a recorded median speedup
(target ≥1.5× on loop/call/array benches; measured, not assumed).

---

## 7. Proposed architecture

**Bytecode becomes a module, the VM one consumer.**

```
include/vm/bytecode.h    ISA v2: opcode table (X-macro), operand formats,
                         encode helpers, constants
include/vm/function.h    program unit (unchanged shape, maybe max-frame field)
include/vm/image.h       format v2
include/vm/vm.h          VM API + host interface (native call, optional alloc)
include/vm/disasm.h      disassembler
src/vm/{vm,image,disasm}.c
src/compiler/byteopt.{c,h}  conservative bytecode pass (depends only on bytecode.h)
```

- **Opcode table as the single source of truth.** One X-macro list defines:
  opcode enum, names (for disasm/debug), operand formats, and (optionally)
  handler tags. Codegen, interpreter, disassembler and docs table are
  generated/checked against it, so they cannot drift.
- **ISA v2 (proposed defaults to be confirmed by measurement):**
  - keep 64-bit fixed-width instructions (byte addressing + 16-bit offsets;
    code size is not the bottleneck at script scale — revisit only with
    I-cache evidence);
  - per-opcode operand formats instead of universal A/B/C/N (fused ops are
    source-only; `CALLK` uses Bx; immediates where useful);
  - add fused branches, `INC`/`ADD_IMM`, `LOADI8`, `CALLK`, `OP_COLLECT`;
  - size-specialized copies only if the profile asks;
  - add an explicit operand-width guard in codegen (turn today's silent 16-bit
    truncation into a diagnostic).
- **Bytecode optimizer:** a small, conservative pass over `Function` code
  between codegen and image write (e.g. `src/compiler/byteopt.c`, depends only
  on bytecode headers): `TEST;JMP`→`JMPF`, dead `MOVEN`s that codegen chose not
  to emit directly, jump threading. Structural fusions that need liveness
  (compare+TEST+JMP) are emitted **by codegen**, where the register allocator
  knows the temp is dead — the optimizer stays local and safe.
- **Disassembler + `-disasm` CLI flag:** the debugging and testing workhorse;
  golden disassembly snapshots make codegen changes reviewable.
- **VM host interface (small):** pass the native table (call + name lookup) into
  the VM instead of reaching for the process-global registry; the interpreter
  keeps `fprintf` for errors for now. This is what makes the VM testable and
  standalone in C, without touching natives.

**Worked example of the target shape** (`i < n` loop):
`LT_JMPF i, n` / `INC i` / `JMP` — 3 dispatches where 9 run today, no copies,
no kind sub-switch (the fused compare has its own opcode).

---

## 8. Risks and open questions

| Risk / question | Mitigation |
|---|---|
| Computed goto vs `-pedantic`/C17 | spike both in Phase 3; options: the `-Wpedantic` pragma around the dispatch, `-Wno-pedantic` for `vm.c`, or keep switch. Decide by measured delta. |
| Codegen churn from ISA v2 | opcode X-macro + disassembler + full suite at every phase; keep fused forms additive at first, delete old ops only when unused. |
| Superinstruction explosion | cap the set; require histogram evidence for each; one table row each. |
| Image v1 breakage | expected (build-coupled); version bump + tests updated deliberately; bundles rebuilt. |
| 16-bit operand ceiling | add a codegen guard immediately; decide widening vs diagnostic in the spec. |
| Frame pool landing in the same files | sequence: pool first or fold into a phase (plan §coordination). |
| Benchmark noise on Windows/WSL | use opcode counts as the stable signal; wall time as corroboration. |
| NaN-boxing temptation | separate plan (issue 04) after the ISA is fast. |

---

## 9. What the plans do with this

`plans/vm_optimization.md` stages the measured, non-architectural work:
harness → disassembler → operand folding → interpreter loop → fused opcodes →
memory verification. `plans/vm_two_level.md` holds the architectural half
(the bytecode module, the linker, the X-form, the host native table) and is
gated on a measured ≥10% win. Each phase is independently shippable and
validated by the existing suite plus the benchmarks. Parser/AST/sema/natives
are out of the diff by construction; the only compiler file in scope is
`codegen.c` (emission).

---

## 10. Baseline (2026-10-15)

Recorded before any of `plans/vm_optimization.md`'s optimization phases landed,
by the harness its Phase 0 built. Reproduce the wall times with
`bash compile.sh bench 7 --bundle`; the counts come from a `-DVM_STATS` build
(`build/probe/stats_build.sh`, scratch).

**Environment.** WSL2 on Windows, AMD Ryzen 7 5800X3D, gcc 12.2.0, `-O2`.
Wall time is machine-dependent and noisy — on this machine a 2× swing between
sessions is normal, so **`best` is the number to compare** (the
least-contended run, closest to the work's true cost) and the opcode counts
are the stable signal.

### 10.1 Wall time (ms, 7 runs)

| benchmark | source best | source median | bundled best | bundled median |
|---|---|---|---|---|
| arith | 165 | 175 | 163 | 166 |
| array | 121 | 132 | 105 | 115 |
| calls | 100 | 104 | 98 | 101 |
| game_loop | 61 | 61 | 52 | 55 |
| json | 142 | 153 | 138 | 142 |
| loop | 106 | 113 | 100 | 101 |
| packed | 161 | 164 | 159 | 161 |
| startup | 15 | 16 | 8 | 9 |
| strings | 298 | 308 | 291 | 293 |

`startup` is the floor: compiling the prelude and the script costs ~7 ms over
the bundled run, and every other benchmark runs long enough (60 ms+) that the
compile is invisible in the source/bundled difference.

### 10.2 Opcode mix

Aggregate over the benchmarks (251 M dispatches; iteration-weighted, so the
arithmetic-heavy ones dominate):

| opcode | share | opcode | share |
|---|---|---|---|
| MOVEN | 34.8% | GETINDEX | 1.7% |
| LOADK | 12.2% | SETFIELD | 1.4% |
| ADD_INT | 9.0% | CONV | 1.2% |
| TEST | 6.9% | SUB_INT | 1.1% |
| JMP | 6.2% | MUL_INT | 1.0% |
| GETFIELD | 5.3% | RETURN | 1.0% |
| COLLECT | 4.5% | CALL | 1.0% |
| LT | 4.4% | NE | 0.9% |
| | | PROMOTE | 0.9% |
| | | APPEND | 0.8% |

Per benchmark, the `MOVEN` share is 26–41%:

| benchmark | dispatches | MOVEN | LOADK | top after those |
|---|---|---|---|---|
| arith | 45.6 M | 31.6% | 17.3% | ADD_INT 9.6% |
| array | 21.8 M | 33.9% | 14.2% | ADD_INT 11.0% |
| calls | 21.1 M | 40.7% | 7.6% | ADD_INT 9.5% |
| game_loop | 13.0 M | 37.7% | 6.3% | GETFIELD 11.6% |
| json | 22.9 M | 25.8% | 13.8% | GETFIELD 8.5% |
| loop | 25.9 M | 41.0% | 9.0% | ADD_INT 16.7% |
| packed | 33.6 M | 41.1% | 8.0% | ADD_INT 14.9% |
| strings | 66.9 M | 32.5% | 13.6% | TEST 9.9% |

### 10.3 The counting loop

`for (local i = 0; i < n; i += 1) { total += i + 1 }` disassembles to **14
dispatches per iteration** (the exit `JMP` runs once, not per iteration):

```
 2  COLLECT
 3  MOVEN    t, i          ; condition: i < n
 4  MOVEN    u, n
 5  LT       c, t, u
 6  TEST     c
 7  JMP      ->exit
 8  MOVEN    v, total      ; total = total + (i + 1)
 9  MOVEN    w, i
10  LOADK    k, 1
11  ADD_INT  w, w, k
12  ADD_INT  total, v, w
13  MOVEN    x, i          ; i += 1
14  LOADK    k2, 1
15  ADD_INT  i, x, k2
16  JMP      ->cond
```

Four of the five `MOVEN`s are read-only copies of a local into a temporary
(the condition's two, the `total` read, and the step's `i` read — where the
destination *is* the local, so `ADD i, i, k` is already correct); the fifth
feeds a temporary destination (`i + 1` must not clobber `i`). This is the
yardstick `plans/vm_optimization.md` measures against: **14 → 9 (operand
folding, §11.3) → 6 (fused opcodes)**.

---

## 11. Phase 2: operand folding (2026-10-15)

`plans/vm_optimization.md` Phase 2: an operand that is a bare local read
borrows the local's register instead of being copied into a temporary. Measured
against §10 by building the same sources with the folding off (a scratch
`-DOBY_NO_FOLD` switch, since removed), so both columns are the same scripts on
the same machine, back to back.

### 11.1 Dispatches

| benchmark | before | after | change |
|---|---|---|---|
| arith | 45.60 M | 32.00 M | −29.8% |
| array | 21.80 M | 17.60 M | −19.3% |
| calls | 21.14 M | 16.33 M | −22.8% |
| game_loop | 13.00 M | 10.41 M | −19.9% |
| json | 22.88 M | 20.79 M | −9.1% |
| loop | 25.93 M | 15.29 M | −41.0% |
| packed | 33.60 M | 27.10 M | −19.3% |
| strings | 66.90 M | 56.10 M | −16.1% |
| **total** | **250.9 M** | **195.5 M** | **−22.1%** |

### 11.2 Wall time (best of 5, ms)

| benchmark | before | after | change |
|---|---|---|---|
| arith | 163 | 112 | −31% |
| array | 117 | 107 | −9% |
| calls | 90 | 85 | −6% |
| game_loop | 59 | 50 | −15% |
| json | 139 | 135 | −3% |
| loop | 100 | 62 | −38% |
| packed | 155 | 142 | −8% |
| strings | 289 | 253 | −12% |

Wall time tracks the dispatch count on the dispatch-bound benchmarks (`loop`
−38% against −41% dispatches, `arith` −31% against −30%); the allocation-bound
ones (`json`, `strings`) move less, as expected.

### 11.3 The counting loop

`for (local i = 0; i < n; i += 1) { total += i + 1 }` is now **9 dispatches
per iteration**, from 14:

```
 2  COLLECT
 3  LT       c, i, n
 4  TEST     c
 5  JMP      ->exit
 6  LOADK    k, 1
 7  ADD_INT  t, i, k
 8  ADD_INT  total, total, t
 9  LOADK    k2, 1
10  ADD_INT  i, i, k2
11  JMP      ->cond
```

All five `MOVEN`s are gone — including the one §10.3 called irreducible: the
copy feeding `i + 1` was `MOVEN t, i` followed by `ADD t, t, k`, and `ADD t, i,
k` is the same thing with the source borrowed (the destination is a fresh
temporary, so nothing is clobbered). The remaining target for Phase 4 is
**9 → 6**.

# LLVM Backend Research: A Native Code Generator Behind the OBY Frontend

**Date:** 2026-10-16
**Scope:** reusing the existing frontend (lexer/parser/sema) with a native
code generator — LLVM, textual IR, or C: the seam, the reusable runtime, the
memory design, the parity harness, and the measurement plan.
**Status:** Research — a design exploration for its own sake. Nothing is
scheduled and no code exists. Companion plan: none yet (the ladder in §7 is
what a plan would stage).

---

## 1. Summary

The frontend carries over whole; the price is the runtime, and above all the
memory model. Five findings, in order of importance:

1. **The seam is one function.** `src/main.c` hands sema's output to
   `codegen_run` (`include/compiler/codegen.h`); a native backend is a second
   consumer of the same `Sema`, with **zero frontend edits**. Sema's tree is
   fully annotated — types, resolved symbols, overload picks, generic
   instantiations, capture layouts, folded indices, bound-method marks — so a
   native backend does no name resolution and no type inference.
2. **The value model is already a C/LLVM model.** `plans/done/runtime_memory.md`
   §1 fixed it: scalars are their C types, user packed types are structs,
   tagged values are 8-byte pointers to `Obj`-headed heap values whose fields
   are C-aligned. Generated code can load and store fields directly;
   `src/core/*` is reusable, and `src/native/*` is reusable **wholesale**
   because the native ABI does not change.
3. **The hard part is memory, and it is an open question the language has not
   answered yet** (the README defers "the memory story" to 1.0). The VM's
   frame pool and arena are *dynamic* bookkeeping; compiled lifetimes are
   *lexical*, so the same ownership classification has a static analogue
   (§5) — most of the pool machinery dissolves rather than ports.
4. **LLVM is the smallest, most replaceable piece.** The three emitter routes
   (§4.2) share everything except the text they print; the exploration can run
   on the toolchain already present (gcc, §8) and swap the emitter last.
5. **The cost is permanent:** two backends kept semantically equal. The 180
   golden tests are the harness that makes parity tractable (§6), and the
   dual-maintenance tax is the thing a go decision actually buys (§9).

Recommendation: if explored, explore it as AOT only, no JIT, no GC, prototype
in rungs (§7), and decide on measured evidence — the same discipline
`vm_rework_research.md` applied to the interpreter.

---

## 2. The seam: what the frontend hands any backend

`src/main.c` runs `frontend_run` (parse + check, `include/compiler/frontend.h`)
and then:

```c
CompiledProgram *prog = codegen_run(&fe.sema, &fe.arena);   // line 52
```

That call is the entire compiler→backend interface. Everything a native
backend needs is in `fe.sema`:

- **Annotations** (`include/compiler/ast.h`): every node carries its resolved
  `type` and `sym`; `SemaInfo` adds what checking learned — a call's `builtin`
  intrinsic, an index's folded `const_index`, a path's `syms`, a function
  literal's `upvalues`/`func_id` and generic `insts`, an `extern`'s
  `native_id`, a literal's folded repeat `count`, a `bound_method` mark.
  Checking may rewrite nodes, so the backend consumes the checked tree, not
  the source.
- **Layout facts**, assigned after bodies are checked: `assign_field_offsets`
  (each member's byte offset and the type's field size) and
  `assign_global_slots` (each global and static member's offset in the
  global block). Both are backend-neutral and needed by any backend.
- **Monomorphism everywhere**: overloads are picked by exact types, generic
  bodies are instantiated as clones per argument set. Nothing in the tree
  needs runtime dispatch — the only indirect calls are first-class function
  values.

The modes that stop before codegen — `-check`, `-printast`, `-printast-all`,
`-emit`, `--lsp` — are backend-independent by construction and stay untouched.
Only `RUN`, `DISASM` and `--bundle` reach a backend today.

---

## 3. Dependency map: what a native backend reuses

| Piece | Where | Native backend |
|---|---|---|
| lexer / parser / sema / diagnostics | `src/compiler/` minus `codegen.c` | **reused as-is** — no VM headers, no edits |
| typed AST + layout facts | `include/compiler/ast.h`, `sema.c` | the backend's input |
| lowering knowledge | `codegen.c` (~2,000 lines) | **ported, not reused**: bound-method thunks, interpolation scratch depth, array builtins, conversions, kind classification |
| value constructors + runtime | `src/core/` (`object`, `string`, `array`, `numbers`, `arena`) | **reused**; the arena survives as a runtime service, the `Obj` header and flags stay |
| native registry and natives | `src/native/`, `include/native/native.h` | **reused unchanged**: `NativeFn(void *args, void *result)` is a C ABI; the registry, ids and fingerprint carry over (a function-pointer getter is a small addition) |
| bytecode layer | `src/vm/` (`vm.c`, `opcode.h`, `function.h`, `image.c`, `disasm.c`), bundle payload | **VM-only**, not reused; `Function`'s shape is the VM's program unit, LLVM's is its own |
| CLI + bundles | `src/cli.c`, `src/main.c`, `core/bundle.c` | new mode (e.g. `-c`/`--native`); `--bundle` stays VM (bytecode) |
| LSP, tests harness, prelude | `src/lsp/`, `tests/`, `src/prelude/` | untouched; the prelude compiles like any script |

Rough sizes for calibration: `codegen.c` 2,029 lines, `sema.c` 5,081,
`src/vm/` 2,082, `src/core/` ~1,030, `src/native/` ~2,460, prelude 2,013
lines of OBY, 180 `.oby` + 23 C tests.

### 3.1 Implicit contracts to keep

These are shared semantics today expressed only by the VM's code; a native
backend must reproduce them (and the report freezes them here):

- **Wrapping integer arithmetic.** The build compiles with `-fwrapv`; LLVM
  gets plain `add`/`mul` (never `nsw`/`nuw`). Floats are IEEE.
- **Runtime errors print `vm error: …` and end the run.** The VM `fprintf`s
  and returns 1; there is no unwinding. `*_runtime_error.oby` tests pin
  non-zero exit plus a `vm error` line, so the prefix is contract.
- **Tagged equality**: strings compare by content (`string_equal`), objects
  and closures by identity-or-null (`values_equal`). Bounds, null member
  access, division by zero, shift range and fixed-array resize are runtime
  errors, not UB.
- **Natives borrow and never retain; their result may alias the argument
  `include/native/native.h`). A native implementation may pass a distinct
  result slot — at least as permissive — but the borrow rule is what keeps
  script-reachable values out of temps.
- **`object::free` is script-visible** (`docs/oby.md` §11): manual, no GC,
  double-free and use-after-free stay UB. Whatever memory scheme lands must
  keep the call meaningful for durable values.
- **Capture semantics**: by value, read-only; mutable sharing is by capturing
  a reference. Freeing a closure releases captured bytes, not their pointees.
- **`args()`** is the process command line. A native executable has no script
  path — an open question (§9).

---

## 4. The three decisions

### 4.1 Artifact: AOT, not JIT

Startup is already 8–15 ms (15 ms source best, 8 ms bundled, §10 of
`vm_rework_research.md`); a JIT's only real win is startup, and caching its
output is AOT with extra machinery. In-process `libLLVM` would contradict the
project's every shape — a 256 KB self-contained binary, built by a shell
script, bundling by copying itself. **JIT is a non-goal.** AOT — compile to an
object/executable, link a small runtime library — is the coherent target.

### 4.2 Emitter route: three options, deliberately deferred

| Route | Build-time cost | Native-compile-time cost | Notes |
|---|---|---|---|
| `libLLVM` via `llvm-c` | ~100 MB dev libraries; WSL/Windows lib friction | none | full control, in-process `.o` emission; C API keeps the tree C |
| textual LLVM IR → `clang -O2` | none | needs `clang` | IR is diffable — the `-disasm` analogue; version drift to pin |
| emit C → `cc` | none | needs a C compiler | `gcc` is already the toolchain; clang's LLVM is still behind it if used |

All three share the AST walker, the runtime interface, the memory lowering and
the parity harness — **they differ only in the text the emitter prints**. The
exploration should not pick one first; it should prototype on the route that
is testable today (emit C; §8 records what is installed) and leave the swap as
a bounded, late decision.

### 4.3 Memory: the exploration

This, not LLVM, is the design work. §5 lays out the shape.

---

## 5. Memory: the dynamic pool and its static analogue

### 5.1 What the VM does, and why it is dynamic

The VM has three tiers (`docs/vm.md` §3): registers (allocation-free), the
frame arena (bump + watermark reset for provably non-escaping payloads), and
the heap (durable values). Codegen already makes the ownership classification
from the consumer (`own_kind` in `codegen.c`, `OwnKind` in
`include/vm/opcode.h`):

| `N` | Ownership | Meaning |
|---|---|---|
| `OWN_DURABLE` | heap | the script's own storage |
| `OWN_POOLED` | heap, frame-pool entry | a temporary |
| `OWN_ARENA` | frame arena | reclaimed by the watermark reset |
| `OWN_LOCAL` | heap, frame-pool entry | a local's value |

The *enforcement* is dynamic because the VM executes operations: `PROMOTE`
before every durable store, `RELEASE` before an overwrite, `COLLECT` at every
loop head and return, `object::free` deferring on pooled values. The pool
exists because pointer values move through registers as opaque byte copies —
the VM cannot know a value's last read; the compiler can.

### 5.2 The translation, mechanism by mechanism

| VM mechanism | Static analogue | Corner to watch |
|---|---|---|
| `OWN_ARENA` + watermark reset | arena save/restore at block exits, loop back-edges and function exits; or real stack allocation for fixed-size values | early exits and `break`/`continue` must run the restore |
| `OWN_POOLED` + `POOL_TEMP` | free at last use (def-use liveness — normally inside the producing statement) | values that span control flow |
| `OWN_LOCAL` + `POOL_LOCAL` | free on reassignment *after* the new value is computed (today's `RELEASE` rule) and at scope exit | locals declared in a loop body — reassignment covers them |
| `PROMOTE` before a durable store | a static fact of the store; no runtime op | conditional stores: `if c { g = x }` promotes on one path only |
| `RELEASE` before overwrite | free the old value at the overwrite point | the accumulator read pattern (`total = total + i`) — free after the read |
| `COLLECT` at loop head / `RETURN` | scope-exit frees; back-edge cleanup only for values that span the body | delayed reclaim after `break` is acceptable (the VM's collect is at the head and misses it too) |
| `RETURN` result handling | ownership transfer through the return value; single-exit cleanup for the frame's remainder | deep recursion: the VM caps at 256 frames, a native stack does not |
| callee-arena string return | keep-in-arena vs copy-to-heap, by call-site consumer | already encoded in codegen; port the decision |
| `ob_set_arena` around native calls | keep as a runtime service | natives allocate their results into it; borrow rule still holds |
| closure capture copy | captured bytes copied into the `Closure` at the literal site | captures are stores — their values promote, statically known |
| `object::free` on pooled/arena values | must not free framework-owned memory | script cannot reach temps (natives borrow), so this holds by construction |

### 5.3 What dissolves rather than ports

The pool bookkeeping itself, the ownership bits in opcode `N` fields, the
`OBJ_F_POOLED`/`OBJ_F_PROMOTED` transitions and the frame watermarks have no
analogue in compiled code: def-use liveness and ownership transfer replace
them. What remains dynamic is small and conservative-answerable:

- **conditional promotion** — classify such a value as durable (heap) and skip
  the free, or emit a conditional cleanup;
- **the string-return adopt/copy** — a call-site decision, already made;
- **reclaim timing after `break`** — free on the edge, or let the enclosing
  scope exit cover it, exactly as the VM's frame end does.

**Leak-first is a valid rung.** `docs/vm.md` states the pool is an
optimization, never a correctness requirement; a backend that never frees has
identical observable behavior (unbounded memory), so parity can be validated
before the memory design lands, then tiers added one at a time.

A native backend can eventually *beat* the VM here — frees at true last use,
stack allocation of non-escaping values, SROA — but parity first is the rule.

---

## 6. Parity: what the suite pins

The 180 `.oby` tests define the semantics a native backend must reproduce
(`docs/compiler.md` §8):

- **`*_error.oby`** — `oby -check` exits non-zero: frontend only, free.
- **`*_runtime_error.oby`** — non-zero exit and a `vm error` line.
- **everything else** — exit 0 and stdout **exactly** equal to the golden
  `.out` (CRLF-folded). This pins arithmetic, conversions, string and float
  formatting, evaluation order, all of it.
- **C tests** (`tests/*.c`) drive compiler internals — unaffected except the
  frontend-memory loop, which keeps exercising the shared frontend.

Divergences to decide explicitly (they are the only known ones):

| Behavior | VM today | Native |
|---|---|---|
| recursion depth | `VM_FRAMES_MAX` 256, frame pool grows | real call stack |
| `args()` | invocation + script path + arguments | no script path |
| bundle | copy of `oby` + bytecode image, no toolchain | needs a toolchain to build; the artifact itself is self-contained |
| `-disasm` | opcode listing, pinned by `tests/disasm_test.c` | analogue: `--emit-c`/IR, diffable |

---

## 7. The prototype ladder

Five rungs, each independently valuable and abandonable. None touches the VM,
the frontend, or the natives.

| Rung | Build | Learns | Acceptance |
|---|---|---|---|
| 1. Emitter dry run | typed AST → C/IR for arithmetic, control flow, one native call (`print`), inspected not run | whether the walker against `codegen.c`'s lowering is a port or a rewrite | generated text reads like the disasm listings |
| 2. Hello world runs | entry, globals, strings, leak-first memory | runtime glue size; the `Obj` model in native code | `hello` example output matches |
| 3. Parity sweep | build-and-diff harness over the `.oby` suite | the corner-case count — the exploration's headline metric | all non-diverging tests pass or are tabulated |
| 4. Memory tiers | arena regions → liveness frees, behind a runtime flag | whether the static translation in §5.2 holds, or gains rows | suite + `OBY_ALLOC_STATS` counters + poison mode |
| 5. Verdict | bench and size measurements (§8) | is a second backend worth its maintenance | recorded table, not prose |

Corner-case counting for rung 3 is concrete: every test failure is classified
either "known divergence" (the §6 table) or "missing lowering" or "the memory
model needs a new rule". The last category is the one that decides the design.

---

## 8. Measurement

Reuse everything: `./compile.sh bench [runs] [--bundle]` for wall time (best
of N; opcode counts are the stable signal on the VM, instruction counts on a
native build), `-DOBY_ALLOC_STATS` for allocation counts (the counters live in
the `src/core` constructors and work in any runtime), the poison-mode idea
(`-DOBY_POOL_POISON`) as a native `-D…_POISON` that overwrites instead of
freeing, so the goldens catch premature frees as wrong output.

Hypotheses to test, not claims:

| Metric | Reference | Hypothesis |
|---|---|---|
| startup | 8–15 ms | ~1–3 ms (no compile, no image load) |
| hot loops | 9 dispatches/iteration (post operand folding; 6 targeted by P-ISA v2) | the MOVEN/LOADK/TEST/JMP/COLLECT shares — ~65% of the opcode mix — become register allocation and fused compares; several×, measured |
| strings/array/json | runtime-call dominated | smaller wins; bounds checks remain |
| hello-world size | bundle: 256 KB + 17–35 KB image | native exe with a static runtime: measure; the `oby-rt` estimate (60–88 KB) from `bundle_size_optimization.md` is the floor reference |
| compile time | ~7 ms VM compile | a `clang`/`cc` invocation per script: tens to hundreds of ms — an iteration-cost decision |

Environment note (checked 2026-10-16): WSL has `gcc`/`cc` (12.2.0 per the
benchmark baseline) and **no** `clang`/`llc`/`llvm-config`. The emit-C route is
testable here today; the textual-IR route would need clang installed. The
Windows side was not checked.

---

## 9. Risks and open questions

| Risk / question | Mitigation |
|---|---|
| Premature frees (use-after-free) in the memory tiers | poison mode; conservative heapify switch; reachable-value rules from §3.1 |
| Dual-backend drift — every future codegen feature lands twice (new intrinsic, bound-method case, literal form) | sema owns all shared facts; the golden suite runs both backends; keep the native emitter additive and tabulate gaps |
| LLVM/clang version drift (textual IR) | pin the IR target; emit-C is a stable fallback; record tool versions with builds |
| Windows/WSL toolchain friction | emit-C works with gcc today; `llvm-c` on MinGW/MSVC is the riskiest combination — why it is deferred |
| "Self-contained" claim weakens | native mode needs a toolchain at build time (not run time); bundles stay VM; document the split |
| Function/closure/calling-convention redesign | keep it minimal: single indirect-call shape for function values, `Closure` captures as today; representation is backend-internal |
| `args()`, recursion depth, and any other §6 divergence | decide per row; a divergence is a documented behavior difference, not a bug |
| Effort | emitter comparable to `codegen.c` (~2–4k lines), runtime glue and harness smaller, the memory tiers the long tail; weeks to a couple of months to reach suite parity |
| The decision itself | the go/no-go is the rung-5 table against the dual-maintenance tax — measured, not argued |

---

## 10. Non-goals and blast radius

- **No JIT** (§4.1), **no GC** — the no-pause stance in `vm_concept.md` and
  the script-visible `object::free` both stand; `plans/done/runtime_memory.md`
  is the memory direction.
- **The VM stays.** Bundles, images, `-disasm` and the default run path are
  untouched; a native mode is an additional artifact mode, not a replacement.
- **The frontend, natives, prelude and LSP are out of the diff by
  construction.** The only compiler file in scope would be
  `codegen.c`-equivalent work in a new backend directory.

---

## 11. What a plan would do with this

If the user schedules it, rungs 1–2 are one phase (emitter + hello world,
leak-first), rung 3 a second (parity sweep and the corner-case table), rung 4
a third (memory tiers, gated on rung 3's table not growing), and rung 5 the
decision gate. Each phase keeps the full suite green on the VM side and stays
additive. Until then this report is the record.

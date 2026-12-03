# VM Performance Optimization Report

> **Superseded (2026-10-14) for planning.** Kept for history only: it predates
> the interpreter/interfaces audit and several of its premises do not hold
> (frames are already a static array; function code grows at compile time, not
> at run time). Current work: `docs/reports/vm_rework_research.md`,
> `plans/vm_optimization.md` and `plans/vm_two_level.md`.

**Date:** 2026-10-14
**Scope:** `src/vm/` (vm.c, function.c, opcode.h, vm.h, image.c)
**Status:** Research / Planning

---

## 1. Executive Summary

The OBY VM is a stack-based bytecode interpreter (`vm_run()` in `src/vm/vm.c`). It processes 64-bit fixed-width instructions (`Instruction` = `uint64_t`) through a large `switch` dispatch loop. Performance is currently limited by:

- Repeated `realloc` calls during function code emission (`function_emit()`)
- Per-instruction dispatch overhead in the interpreter loop
- Memory allocation churn for stack frames, constants, and temporary values
- No JIT or tiered execution

This report identifies concrete optimization strategies with priority, impact, and estimated effort.

---

## 2. Current Architecture

### 2.1 Instruction Format (`include/vm/opcode.h`)

```c
typedef uint64_t Instruction;
/* op:8 | A:16 | B:16 | C:16 | N:8 */
```

- `OP_GET(i)` extracts opcode (low 8 bits)
- `OP_A(i)`, `OP_B(i)`, `OP_C(i)` extract operand fields
- `OP_N(i)` carries `ValueKind` (tagged, byte, int32, float32, int64, float64, uint32, uint64)

### 2.2 Interpreter Loop (`src/vm/vm.c:216`)

```c
int vm_run(VM *vm, Function *program) {
    // Frame setup
    for (;;) {
        Instruction ins = f->fn->code[f->ip++];
        switch (OP_GET(ins)) {
            case OP_HALT: return 0;
            case OP_LOADK: ...
            case OP_ADD_INT: ...
            // ~60 opcode cases
        }
    }
}
```

### 2.3 Function Code Allocation (`src/vm/function.c`)

```c
void function_emit(Function *f, Instruction ins) {
    if (f->code_len == f->code_cap) {
        size_t cap = f->code_cap ? f->code_cap * 2 : 16;
        Instruction *p = realloc(f->code, cap * sizeof(Instruction));
        f->code = p;
        f->code_cap = cap;
    }
    f->code[f->code_len++] = ins;
}
```

Every function that grows beyond its initial 16 instructions triggers `realloc`. For large functions or many functions, this creates significant overhead.

---

## 3. Performance Bottlenecks (Evidence-Based)

### 3.1 Memory Allocation Overhead

**Location:** `function_emit()` (`function.c:34-43`)

**Problem:** Dynamic growth via `realloc` for every function's bytecode.

**Evidence:**
- `function_init()` sets `code_cap = 0`
- `function_emit()` doubles capacity on overflow
- Each `realloc` may copy the entire code array

**Impact:** High for programs with many functions or large functions.

### 3.2 Interpreter Dispatch Overhead

**Location:** `vm_run()` (`vm.c:233-243`)

**Problem:** Every instruction requires:
1. Fetch from `f->fn->code[f->ip++]`
2. Extract opcode via `OP_GET(ins)`
3. Large `switch` dispatch
4. Extract operands via macro expansions

**Evidence:** The loop is a single `for(;;)` with a `switch` covering ~60 cases. No inline caching or direct threading.

**Impact:** High — this is the core execution path.

### 3.3 Stack Frame Management

**Location:** `vm_run()` (`vm.c:216-226`)

**Problem:** Frame setup pushes to `vm->frames[]` array; each call/return updates `frame_count`, `base`, `ip`, etc.

**Evidence:** `stack_ensure()` checks capacity; `Frame` struct holds `fn`, `closure`, `ip`, `base`, `ret_base`.

**Impact:** Medium — overhead per function call.

### 3.4 Constant Pool Access

**Location:** `OP_LOADK` (`vm.c:244-260`)

**Problem:** Each constant load accesses `f->fn->consts[OP_BX(ins)]` — array lookup per instruction.

**Evidence:** `function_add_const()` uses `realloc` for constant array growth.

**Impact:** Low-Medium — frequent for programs with many literals.

---

## 4. Optimization Strategies

### 4.1 High Priority: Pre-allocate Function Code (Bump Pointer)

**Strategy:** Replace `realloc` with a pre-allocated pool or larger initial block.

**Implementation:**
- Initialize `code_cap` to 256 or 1024 instead of 0
- Use a bump-pointer allocator for incremental growth
- Only `realloc` when near the end of the block (e.g., > 90% full)

**Expected Impact:** 30-50% reduction in allocation overhead for typical programs.

**Files:** `src/vm/function.c`

---

### 4.2 High Priority: Ring Buffer / Arena Stack

**Strategy:** Replace per-frame `realloc`/`free` with a fixed-size ring buffer or arena.

**Implementation:**
- Allocate a fixed-size array for `vm->frames` (e.g., 1024 frames)
- Use `frame_count` as a pointer into the array
- Reset `frame_count` to 0 on program exit instead of freeing

**Expected Impact:** Eliminates per-call frame allocation; improves cache locality.

**Files:** `src/vm/vm.c`, `include/vm/vm.h`

---

### 4.3 Medium Priority: Hot-Path Inlining

**Strategy:** Inline the most frequent arithmetic operations directly in the interpreter loop.

**Implementation:**
- For `OP_ADD_INT`, `OP_SUB_INT`, `OP_MUL_INT`, `OP_DIV_INT`, `OP_NEG_INT`: extract operands and compute directly without full switch overhead
- Consider a fast-path for `OP_LOADK` followed by arithmetic (common pattern)

**Expected Impact:** 10-20% speedup for numeric-heavy programs.

**Files:** `src/vm/vm.c`

---

### 4.4 Medium Priority: Branch Prediction Improvements

**Strategy:** Restructure the opcode switch to improve CPU branch prediction.

**Implementation:**
- Group arithmetic opcodes together (already partially done)
- Place most common opcodes (`OP_LOADK`, `OP_ADD_INT`, `OP_MOVE`, `OP_JMP`) at the top of the switch
- Consider using `goto` or computed goto for direct threading (advanced)

**Expected Impact:** 5-15% improvement depending on CPU architecture.

**Files:** `src/vm/vm.c`

---

### 4.5 Low Priority: JIT Compilation (Long-Term)

**Strategy:** Compile hot functions to native code.

**Implementation:**
- Identify hot functions via profiling
- Compile bytecode to native using LLVM/Cranelift or a simple x86/ARM emitter
- Fall back to interpreter for cold paths

**Expected Impact:** 5-10x speedup for compute-heavy loops.

**Files:** New module (e.g., `src/vm/jit.c`)

---

### 4.6 Low Priority: Memory Layout Optimization

**Strategy:** Improve cache locality for stack and code.

**Implementation:**
- Place frequently accessed stack slots contiguously
- Use `__attribute__((aligned(64)))` for critical structures
- Consider struct-of-arrays for stack values instead of array-of-structs

**Expected Impact:** 5-10% improvement on modern CPUs.

---

## 5. Implementation Plan

| Phase | Task | File(s) | Effort | Impact |
|-------|------|---------|--------|--------|
| 1 | Pre-allocate function code (256/1024 initial) | `function.c` | Low | High |
| 2 | Arena/stack ring buffer | `vm.c`, `vm.h` | Medium | High |
| 3 | Hot-path arithmetic inlining | `vm.c` | Medium | Medium |
| 4 | Switch restructuring / branch hints | `vm.c` | Low | Low-Medium |
| 5 | Profile-guided optimization | New | High | High |

---

## 6. Quick Wins (Can Be Done Immediately)

1. **Change `function_init()`** to set `code_cap = 256` instead of `0`
2. **Modify `function_emit()`** to only `realloc` when `code_len > code_cap * 0.9`
3. **Add `__builtin_expect()`** hints to common branches in `vm_run()`
4. **Use `memcpy` instead of loops** for `OP_MOVEN` (already done, verify)

---

## 7. Conclusion

The VM has clear optimization potential in memory management and interpreter dispatch. The highest-impact, lowest-effort changes are:

- **Pre-allocate function code** (eliminates `realloc` overhead)
- **Arena-based stack** (eliminates per-call allocation)
- **Hot-path inlining** (reduces dispatch overhead)

These three changes together could provide a 2-3x speedup for typical programs without requiring a full JIT or major architectural changes.

---

*Report generated from codebase analysis of `src/vm/` directory and `include/vm/` headers.*

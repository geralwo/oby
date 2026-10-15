# Runtime Heap Allocation Audit

**Date:** 2026-10-14
**Scope:** the script/VM runtime — `src/vm/`, the runtime value types in `src/core/` (`array.c`, `string.c`, `object.c`, `closure.c`), `src/native/`, and the code the prelude compiles to. The frontend/compiler/LSP paths are out of scope: their allocations are one-time per compile and were audited for correctness in `docs/reports/string_optimization.md`.
**Status:** Audit / Planning

---

## 1. Executive summary

The runtime allocates far less than a typical dynamic VM, because the machine is statically typed and byte-addressed: arithmetic, comparisons, moves, global/field access and every packed type touch no heap at all. What remains clusters in four predictable places:

1. **Value constructors** — `String`, `Array`, `Object`, `Closure` creation, plus array growth.
2. **Native calls** — each native that returns text or a container allocates it.
3. **The VM's own state** — the stack grows by `realloc` (amortized, persists), globals are one `calloc`.
4. **Startup** — image load and bundle payload, once per run.

The single most common runtime allocation is a **String**: every `to_str`, `slice`, `read_line`, JSON field, plus every interpolation result. Strings are already the leanest heap value (one `malloc` for struct + bytes + view, `src/core/string.c:22`), so further string wins are about *counting* (`docs/reports/string_optimization.md`), not layout.

Concrete findings, in order of payoff:

- **`io::path_copy` is pure waste** — it `malloc`s a copy of every path argument, but `string_data(s)` is already NUL-terminated. Removing it deletes one `malloc` + one `free` from **every** path-based native (`open`, `size`, `exists`, `is_dir`, `remove`, `rename` ×2, `mkdir`, `rmdir`, `read_dir`, `getenv`). (`src/native/io.c:204`)
- **`{}` objects cost two allocations, not one** — `object_new` mallocs the struct and then `calloc`s the field bytes. The field buffer can ride in the same block (String already does this). (`src/core/object.c:4`)
- **Capturing closures cost two allocations** — same fold applies. They are created on *every evaluation* of the literal, so a callback made per frame pays this per frame. (`src/core/closure.c:7`)
- **Read paths double-buffer** — `read_line`/`read_all`/`read_string` build in a throwaway heap buffer and then copy into the `String`, 2+ allocations and a copy per call. (`src/native/io.c:381`, `:458`, `:335`)
- **Interpolation pays 2 transient allocations per evaluation** (builder array + its buffer) that the VM could own as a reusable scratch buffer; `str_buf_build` already guarantees the builder never escapes. (`src/vm/vm.c:690` + `src/native/strings.c:266`)
- **Unnamed temporaries leak until freed**: this is known and scheduled (`plans/frame_pool.md`); this audit only counts it.
- **Startup image load** allocates per function (`image.c`); acceptable, listed for completeness.

Nothing here changes the language; almost all of the above is internal.

---

## 2. Method

- Collected every `malloc`/`calloc`/`realloc`/`free` call under `src/`, then classified by reachability from the runtime entry points:
  - `vm_run()` (`src/vm/vm.c:199`) → opcodes → value constructors,
  - `OP_CALLNATIVE` → the native registry (`src/native/native.c:50`),
  - the compiled prelude (`src/prelude/*.oby`), which lowers to those same opcodes/natives.
- Excluded by call graph: lexer/parser/sema/codegen (`src/compiler/`), `src/lsp/`, `src/core/arena.c`, `src/util.c`, `src/core/embed.c`, and `read_file`/`bundle_command` in `src/main.c`. The bundle/image startup path is one-time too, but it is listed separately in §3.4 because it is part of *running* a bundled script.
- Counts in the tables are **allocations per call**, peak; pairs that are freed within the same call are marked *transient*.

---

## 3. Allocation sites

### 3.1 VM lifecycle and core (per run)

| Site | Allocations | When | Notes |
|---|---|---|---|
| `vm_init` (`src/vm/vm.c:178`) | 1 × `calloc` (`globals`) | startup | once per run |
| `stack_ensure` (`src/vm/vm.c:15`) | 1 × `realloc` on growth | deep calls / large frames | 4 KB start, doubles; amortized, persists for the run |
| `vm_free` (`src/vm/vm.c:186`) | — | teardown | frees globals + stack |
| Frames (`vm->frames[]`) | **0** | every call | static array in `VM`, `VM_FRAMES_MAX` = 256 — already allocation-free |
| `OP_CALL` (`src/vm/vm.c:889`) | 0 (except `stack_ensure`) | every call | no per-frame heap |
| `OP_NEWOBJ` (`src/vm/vm.c:686`) | **2** — `malloc` struct + `calloc` data | every `{}` | `object_new` |
| `OP_NEWARRAY` (`src/vm/vm.c:690`) | **1–2** — `malloc` struct (+ `realloc` buffer if capacity ≥ 1) | every array literal | `array_new` + `array_reserve` |
| `OP_APPEND` / `OP_ARRAY_INSERT` / `OP_ARRAY_REPEAT` (`src/vm/vm.c:703`, `:787`, `:852`) | 0 amortized, 1 `realloc` on growth (capacity ×2) | pushes/inserts | growth is geometric; `OP_ARRAY_REPEAT` reserves once |
| `OP_CLOSURE` (`src/vm/vm.c:919`) | **1–2** — `malloc` struct (+ `malloc` captures) | each evaluation of a capturing function literal | non-capturing literals are constants (`LOADK`, 0) |
| `OP_CALLNATIVE` (`src/vm/vm.c:956`) | native-dependent | each native call | see §3.3 |

### 3.2 Value constructors (`src/core/`)

| Constructor | Allocations | Used at runtime by |
|---|---|---|
| `string_new_len` / `string_new` (`string.c:22`) | 1 — struct + bytes + view in one block | every native that returns a String |
| `string_concat` (`string.c:47`) | 1 | `str_concat` native |
| `array_new` (`array.c:18`) | 1 — struct | `OP_NEWARRAY`, natives returning arrays |
| `array_reserve` (`array.c:47`) | 1 × `realloc` | first push, growth, `array_reserve` |
| `array_swap` (`array.c:253`) | **1 × `malloc` per call** for the temp element | only `tests/array_test.c` today; a latent per-swap heap call in a sort API |
| `object_new` (`object.c:4`) | **2** — struct + zeroed data | `OP_NEWOBJ` |
| `closure_new` (`closure.c:7`) | **1–2** — struct + capture bytes | `OP_CLOSURE` |

No GC: everything above is released only by `object::free` (`src/native/memory.c:14`) or process exit.

### 3.3 Natives (`src/native/`)

Counts are per call; "transient" means freed before the native returns.

| Native | Allocations | Notes |
|---|---|---|
| `io_open`, `io_size`, `io_exists`, `io_is_dir`, `io_remove`, `io_rename`, `io_mkdir`, `io_rmdir`, `io_read_dir`, `io_getenv` (`io.c:204`) | 1 transient (`path_copy`) each; `rename` 2 | **avoidable**: the String's bytes are NUL-terminated |
| `io_read_string` (`io.c:335`) | 2 transient — read buffer + String copy | read into the result block instead |
| `io_read_bytes` (`io.c:355`) | 2 — array struct + buffer | zeroed buffer |
| `io_read_line` (`io.c:381`) | 1 transient `malloc` (128 B) + growth `realloc`s + 1 String | 2+ per line |
| `io_read_all` (`io.c:458`) | 1 transient `malloc` (4 KB) + growth `realloc`s + 1 String | files could be `fstat`-sized exactly |
| `io_read_dir` (`io.c:672`) | 2 + one String per entry + push-growth reallocs | count/estimate unknown up front |
| `io_args` (`io.c:703`) | 2 + one String per arg + push-growth reallocs | count is known (`os_args_count`), could reserve |
| `io_cwd` (`io.c:720`) | 1 transient (`getcwd` buffer) + 1 String | |
| `io_print`, `io_flush`, `write`, `read`, `read_char`, `seek`, `tell`, `close`, `is_tty`, `fd_size`, `last_error` | **0** | buffered stdout is static |
| `to_str` (`strings.c:13`) | 1 (none for a String argument) | int/float/bool/closure/null formatting |
| `str_concat` (`strings.c:49`) | 1 | |
| `str_slice` (`strings.c:58`), `str_from_bytes` (`strings.c:73`) | 1 | |
| `str_buf_add_*` (`strings.c:190`–`262`) | 0 if capacity suffices, else 1 `realloc` (×2) | the interpolation builder |
| `str_buf_build` (`strings.c:266`) | 1 String, then frees the builder (2 frees) | |
| `int_to_str` family, `double_to_str` (`numbers.c:16`, `:82`, `:92`, `:109`) | 1 each | |
| `json_parse` (`json.c:53`) | 1 for the whole document (vendor `json.h`) | one `free` in `json_free` |
| `json_as_string`, `json_key_at`, `json_error` (`json.c:162`, `:105`, `:241`) | 1 each | a String per field/bool/number access |
| `json_to_minified`, `json_to_pretty` (`json.c:206`, `:220`) | 2 transient (vendor text + String copy) | |
| `input_text` (`input.c:380`) | 1 per call | game loops call it per frame |
| `input_poll`/`input_wait` (`input.c:80`) | 0 amortized — `g_text` `realloc`s only while typing, then persists | |
| `net_connect`, `net_listen`, `net_resolve` (`net.c:59`, `:90`, `:149`) | libc `getaddrinfo` heap; `net_resolve` +1 String | freeaddrinfo'd |
| `term_*` (`terminal.c`), `time_*` (`time.c`), `ob_rand` (`random.c`), `os` helpers (`os.c`) | **0** | stack buffers only — the model to copy |
| `native_init` (`native.c:24`) | 1 array + growth | once per process |

### 3.4 Startup and teardown (bundled binaries)

| Site | Allocations | Notes |
|---|---|---|
| `bundle_read_payload` (`src/core/bundle.c:66`) | 1 × whole payload | held for the run, freed after |
| `image_load` (`src/vm/image.c:368`) | `calloc` function table; per function: struct, name copy, code, const-pool growth `realloc`s, up tables; 1 String per string constant; 1 fixups array | once per run; bounded by program size |
| `image_free` (`src/vm/image.c:427`) | — | teardown |

`function_emit`/`function_add_const` (`src/vm/function.c:42`, `:53`) and `image_write` (`src/vm/image.c:102`) also allocate, but only during compile/bundle, not during a run.

### 3.5 Compiled prelude (OBY-level patterns that allocate)

These are not C sites; they are the operations the standard library performs at runtime. Each lowers to the opcodes/natives above.

| Operation | Allocations per call |
|---|---|
| `s + t` (String) | 1 |
| `"${...}"` interpolation | 3 (builder struct + buffer + result), 2 freed |
| `[a, b, c]` array literal | 2 (struct + buffer) |
| `{...}` object literal | 2 |
| capturing function literal | 1–2 |
| `i.to_str()`, `x.to_str()` | 1 |
| `s.slice(a, b)` | 1 |
| `s.trim()` (`String.oby:127`) | 2 — `trim_start` result is dropped by `trim_end` |
| `s.split(sep)` (`String.oby:83`) | 1 array + 1 slice-String per part + growth |
| `s.join(parts, sep)` (`String.oby:191`) | interpolation per element (1 result + 2 transient each) |
| `s.replace(...)` (`String.oby:171`) | one interpolation + one slice per match |
| `StringBuilder.append(s)` (`String.oby:230`) | byte-by-byte pushes; `realloc` growth (amortized) |
| `StringBuilder.append_int/append_float` (`String.oby:240`, `:244`) | **1 wasted String per call** (`n.to_str()`), then a copy |
| `StringBuilder.to_string` (`String.oby:258`) | 1 |
| `File::write_line` (`File.oby:75`) | interpolation per call |
| `List::push`, `Map::set`, `Set::add` | 0 amortized, `realloc` on growth |
| `List::clone/map/filter`, `Set::clone` | 1 object + 2 arrays (+ element copies) each |
| `List::sort` | 0 (`items[j+1] = items[j]` moves, no swap temp) |
| `Json::parse` (`Json.oby:96`) | vendor document + a String per string value + a `Json` object (2 each) + `Map` arrays |
| `Json::to_string` (`Json.oby:270`) | StringBuilder growth + 1 result |

---

## 4. Per-operation cost, end to end

Measured 2026-10-15 with `tools/alloc_probe.c` (`./compile.sh alloc-probe`),
1000 iterations per script (`build/probe/p_*.oby`), divided by the iteration
count. "Allocations" counts allocator calls; the compile-time phases are
excluded (the probe resets the counters before `vm_run`). The one per-run
allocation not listed is the VM stack's first growth (1 `realloc`).

This is the **baseline**: Phase 1 of `plans/runtime_memory.md` has since
removed the transient rows (`io::exists` → 0, the read paths → 1, `${...}` →
1); that plan records the current numbers.

| Script | Runtime allocations (peak) | Measured |
|---|---|---|
| `a = b + 1` (ints), `if`, `while`, packed types, `vec3i`, member access | **0** | 0 |
| function call (non-capturing) | **0** (frame is static) | 0 |
| `"a" + "b"` | 1 | 1 string |
| `"${x}"` | 3 (2 freed) | 1 string + 1 array + 1 array_buf, 2 freed |
| `[]` empty literal | 1 | 1 array |
| `[1, 2, 3]` | 2 | 1 array + 1 array_buf |
| `l.push(x)` | 0 amortized, 1 on growth | 1 array + 9 array_buf per 1000 pushes |
| `{}` object | 2 | 1 `malloc` + 1 `calloc` |
| capturing `() -> ...` literal | 1–2 per evaluation | 2 (struct + captures) |
| `i.to_str()` | 1 | 1 string |
| `s.slice(0, n)` | 1 | 1 string |
| `io::read_line(f)` | 2+ (1 freed) | 1 string + 1 transient, 1 freed |
| `io::exists(p)` | 1 (freed) — should be 0 | 1 transient, freed |
| `print(s)` | 0 | 0 |
| `term_move_to(x, y)` | 0 | 0 |

---

## 5. Findings and opportunities

Ranked by (saving × frequency) / risk. Items marked **scheduled** are already covered by a plan; the rest are new.

### 5.1 Low-risk wins

**O1 — Drop `io::path_copy` entirely.**
`string_data(s)` already points at NUL-terminated bytes (`string.c:29`), and syscalls never modify the argument, so the copy is pointless. Replace the 11 call sites with `string_data(args[i].as.str)`. Saves 1 `malloc` + 1 `free` per filesystem native call (`rename` two). Same for `io_getenv`'s name. (`src/native/io.c:204`)

**O2 — One allocation per `{}` object.**
`object_new` does `malloc(sizeof(Object))` then `calloc(1, size)`. Allocate `sizeof(Object) + size` once, `memset` the tail, point `data` at it; `object_free` becomes one `free`. Tail is 8-aligned (`sizeof(Object)` = 24 on 64-bit), which covers every kind the VM stores (packed fields are byte-tight, tagged fields 16 B with alignment 8). Saves 1 of 2 allocations per object. (`src/core/object.c:4`)

**O3 — One allocation per capturing closure.**
Same fold for `closure_new` (`sizeof(Closure)` = 24, captures need ≤ 8-byte alignment). Closures are created per evaluation of the literal, so this halves the cost of callback-per-frame patterns. (`src/core/closure.c:7`)

**O4 — Reserve known-size arrays.**
`io_args` knows the count (`os_args_count()`); `io_read_dir` can reserve a modest capacity before the loop. Removes the initial 4/8/16 growth `realloc`s. (`src/native/io.c:703`, `:672`)

**O5 — `array_swap`'s per-call `malloc`.**
Use a small stack buffer for elements ≤ 64 B (all VM values are ≤ 16 B) and fall back to `malloc` above. Currently only the C test calls it, but it is public API used by sorts. (`src/core/array.c:253`)

**O6 — `StringBuilder::append_int/append_float` should not go through `to_str`.**
The `str_buf_add_int`/`_float` natives (`strings.c:200`, `:230`) already format straight into a byte buffer; the prelude can declare them as externs and append with them, dropping 1 String per number appended (also in `File::write_line`-style paths once they use the builder). This mirrors what codegen already does for interpolation. (`src/prelude/String.oby:240`)

### 5.2 Read-path reshapes (medium)

**O7 — Read directly into the result String.**
Add a constructor `string_alloc(capacity)` that allocates the one-block String with a capacity, read into `string_data(s)`, then finalize (length + hash). Applies to:
- `read_string`: allocate the requested capacity, read once, finalize with `got` — removes the transient buffer and the copy (`src/native/io.c:335`);
- `read_all`: same with growth (`realloc` + patch the embedded view's `buffer`, it points inside the block); for regular files, `fstat` gives the exact capacity up front (`src/native/io.c:458`);
- `read_line`: harder (growth while scanning, and the per-fd read buffer already exists); a stack scratch buffer for short lines (e.g. ≤ 512 B, the common case) removes the transient `malloc` for most lines, and a per-fd persistent line buffer removes it for all (`src/native/io.c:381`).
Saves 1–2 allocations and one copy per read.

**O8 — A VM-owned interpolation scratch builder.**
The builder is compiler-owned by construction: `str_buf_build` frees it, codegen never lets it escape, and `plans/frame_pool.md` explicitly excludes it from pooling. Instead the VM can keep one growable `byte[]`/buffer in `VM` (or reuse the frame pool machinery) across interpolations: `str_buf_add_*` append into it, `str_buf_build` copies out and *resets* instead of freeing. Removes the builder struct allocation and its buffer allocation per interpolation (2 transient `malloc`s + 2 `free`s → amortized 0), leaving the result String as the only allocation. Requires a VM-scratch argument to the builder natives or a small opcode. (`src/native/strings.c:266`, `src/vm/vm.c:690`)

**O9 — JSON field strings.**
`json_as_string`/`json_key_at` allocate a String per access; a script walking a big document allocates one per field/value. With string views (language issue 06) these could be views into the document; until then, document the cost. (`src/native/json.c:105`, `:162`)

**O10 — `input_text` per frame.**
Returns a fresh String per call. A per-native reusable String (invalidated by the next `input_poll`, which the docs already imply for the batch) would remove the allocation from game frame loops. Needs a documented borrowing rule or a native-scratch string. (`src/native/input.c:380`)

### 5.3 Structural / scheduled

**O11 — Frame-scoped temporaries pool — scheduled.**
`plans/frame_pool.md` gives unnamed interpolation/`to_str`/prelude intermediates an owner and reclaims them at loop heads. That fixes heap *growth* (the leak side), not allocation count. The per-operation counts in §4 stay; the retained-bytes curve flattens.

**O12 — Frame-local bump arena — filed (issue 13).**
Once temporaries are frame-owned, non-escaping ones can be bump-allocated, removing `malloc`/`free` from the hot creation paths (`to_str`, slices, interpolation results, small arrays).

**O13 — Array struct + first buffer in one block.**
`array_new` + first `array_reserve` is 2 allocations for `[1,2,3]`; an inline first capacity (like String's one-block layout) would make it 1 and let growth detach. Invasive: `Array` is embedded in `String` views and is public C API; note only, don't do casually.

**O14 — Startup image/payload.**
`image_load` allocates per function and `bundle_read_payload` holds a full copy of the image for the run (pointers into the payload would need ownership tracking). Startup-only; fine to leave, but a single-block function arena would trim it.

### 5.4 Not worth changing (and why)

- **Strings as one block** — already optimal; further wins are SSO/pool, which need the frame pool first (assessed in `docs/reports/string_optimization.md`).
- **Static natives** (`terminal.c`, `time.c`, `random.c`, `os.c`) — zero heap; the pattern to keep.
- **`vm_init`/frames/stack** — once per run / amortized; no per-call allocation to remove.
- **`function_emit`/`function_add_const` growth** — compile-time only.

---

## 6. Measurement

Existing tools to verify changes:

- `tests/vm_memory_test.c` — compile+run retention via `mallinfo2`; catches leaked temporaries per cycle.
- The counting allocator probes described in `plans/string_optimization.md` (scratch `build/` probes using `--wrap` around `malloc`/`free`; not checked in) — the right tool for allocation *counts*.
- `bash compile.sh test` — the full suite (`tests/*.oby` golden-output tests plus the `tests/*.c` C tests); any lifetime mistake shows up as wrong output or a crash.

Suggested addition: a `-DOBY_ALLOC_STATS` build with counters in the constructors (`string_new_len`, `array_new`/`reserve`, `object_new`, `closure_new`) and natives, dumped at exit. This makes each item above measurable before/after and catches regressions in allocation count, which retention tests do not.

Validation order for any implementation: (1) the specific probe, (2) `tests/vm_memory_test.c`, (3) full suite.

---

## 7. Priority

| # | Item | Saves | Risk | Effort |
|---|---|---|---|---|
| O1 | Remove `path_copy` | 1 malloc+free per fs native call | Low | Low |
| O2 | One-block `Object` | 1 of 2 allocs per `{}` | Low | Low |
| O3 | One-block `Closure` | 1 of 2 allocs per capturing literal | Low | Low |
| O6 | Builder `append_int/float` natively | 1 String per append | Low | Low |
| O4 | Reserve `args`/`read_dir` | growth reallocs | Low | Low |
| O5 | `array_swap` stack temp | 1 malloc+free per swap | Low | Low |
| O7 | Read into result String | 1–2 allocs + a copy per read | Medium | Medium |
| O8 | Interpolation scratch builder | 2 transient allocs per interpolation | Medium | Medium |
| O9 | JSON views | 1 String per field access | Medium (needs views) | High |
| O11 | Frame pool | heap growth (leaks) | — | scheduled |
| O12 | Bump arena | allocation count of temporaries | — | filed |

---

## Appendix A — direct allocation sites in runtime scope

Line numbers as of this audit.

```
src/vm/vm.c:19     stack_ensure            realloc stack
src/vm/vm.c:180    vm_init                 calloc globals
src/core/array.c:19   array_new             malloc struct
src/core/array.c:51   array_reserve         realloc buffer (shrink case)
src/core/array.c:65   array_reserve         realloc buffer (grow case)
src/core/array.c:262  array_swap            malloc temp element
src/core/string.c:24  string_new_len        malloc struct+bytes+view
src/core/string.c:49  string_concat         malloc struct+bytes+view
src/core/object.c:5   object_new            malloc struct
src/core/object.c:12  object_new            calloc field bytes
src/core/closure.c:8  closure_new           malloc struct
src/core/closure.c:12 closure_new           malloc captures
src/native/io.c:207     path_copy           malloc path copy (11 call sites)
src/native/io.c:219     buf_append          realloc scratch
src/native/io.c:341     read_string         malloc read buffer
src/native/io.c:386     read_line           malloc line buffer
src/native/io.c:462     read_all            malloc read buffer
src/native/io.c:475     read_all            realloc read buffer
src/native/io.c:725     cwd                 malloc getcwd buffer
src/native/input.c:83   text_push           realloc text buffer (persists)
src/native/net.c:70/104/159  getaddrinfo    libc (freed via freeaddrinfo)
src/native/json.c:59    json_parse_ex       vendor: whole document
src/native/json.c:212/229 json_write_*      vendor: text buffer
src/core/bundle.c:66    bundle_read_payload malloc payload (startup)
src/vm/image.c:108/118/281/292/351/352/382/384/392  image load (startup)
```

Indirect allocation (through constructors): `OP_NEWOBJ`, `OP_NEWARRAY`, `OP_CLOSURE`, `OP_APPEND`/`INSERT`/`REPEAT` growth, `io_read_dir`, `io_args`, `io_read_bytes` (`new_bytes_value`), `str_slice`, `str_from_bytes`, `to_str`, all `*_to_str`, `str_concat`, `str_buf_build`, `input_text`, `net_resolve`, `json_as_string`/`json_key_at`/`json_error`.

Out of scope, listed for boundary clarity — frontend/compiler/LSP: `src/core/arena.c` (all), `src/compiler/*` (parser/sema/codegen working arrays, diagnostics), `src/lsp/*`, `src/util.c:read_file`, `src/main.c` (bundle build/CLI), `src/vm/function.c` (`function_emit`, `function_add_const` — compile/bundle time), `src/vm/image.c:image_write`.

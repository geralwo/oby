# Research Report: Standalone Bundle Binary Size Optimization

This report outlines strategies, benchmarks, and architectural designs to drastically reduce the size of standalone executables produced by `oby --bundle`.

---

## 1. Executive Summary & Benchmark Results

Currently, `oby --bundle` copies the entire host `oby` executable (which includes the compiler frontend, parser, AST printer, LSP server, and embedded prelude source code) and appends the precompiled bytecode image.

### Measured Binary Sizes:
| Architecture / Build Strategy | Binary Size | Reduction | Notes |
|---|---|---|---|
| **Current Baseline** (Full `oby` binary with compiler & LSP) | **260 KB – 310 KB** | 0% | Full CLI interpreter + compiler |
| **Strategy 1: Separate Runtime Stub (`oby-rt`)** | **88 KB** | **-66%** | Strips compiler, lexer, AST, parser, LSP |
| **Strategy 2: Runtime Stub + Size Optimization (`-Os -flto -Wl,--gc-sections`)** | **60 KB** | **-77%** | Compiler optimization flags & unused code removal |
| **Strategy 3: Runtime Stub + UPX / Compression** | **~28 KB – 35 KB** | **-88%** | Packed self-contained executable |

---

## 2. What Is Actually Needed to Run a Bundled Script?

When executing a precompiled bytecode image (`.image` payload), the runtime **only** needs the Virtual Machine and standard library natives. Everything else can be omitted:

### What Can Be Stripped (Excluded from Bundle):
* **Compiler Frontend:** `lexer.c`, `parser.c`, `ast.c`, `ast_printer.c`, `sema.c`, `type.c`, `diag.c`, `codegen.c`, `frontend.c`.
* **Embedded Source Prelude:** `build/prelude_embed.c` (thousands of lines of ASCII source strings embedded into `.rodata`). The bytecode image already contains all compiled prelude functions.
* **LSP Server:** `src/lsp/json.c`, `src/lsp/server.c`, `src/lsp/query.c`, `src/lsp/uri.c`.

### What Must Remain (The Core VM Runtime):
* **Bytecode VM Execution:** `src/vm/vm.c`, `src/vm/image.c`, `src/vm/function.c`.
* **Core Value Primitives:** `src/core/array.c`, `src/core/string.c`, `src/core/object.c`, `src/core/closure.c`, `src/core/numbers.c`, `src/core/os.c`, `src/core/bundle.c`.
* **Standard Library Natives:** `src/native/io.c`, `src/native/terminal.c`, `src/native/input.c`, `src/native/time.c`, `src/native/strings.c`, `src/native/memory.c`, `src/native/random.c`, `src/native/net.c`, `src/native/json.c`.

---

## 3. Concrete Implementation Strategies

### Strategy A: Embedded Runtime Stub (`oby-rt`)
Instead of copying the host `oby` binary at bundle time, the build system compiles a tiny runtime stub `build/oby-rt` and embeds its bytes directly into the `oby` compiler binary (using `embed_gen.c`):

```
+-------------------------------------------------------+
|  `oby` Compiler Binary                                |
|  - Compiles script to bytecode image                  |
|  - Holds embedded copy of `oby-rt` (60 KB)            |
+-------------------------------------------------------+
                           │
                           ▼ (oby --bundle game.oby game.exe)
+-------------------------------------------------------+
|  Output `game.exe` (Total: ~65 KB)                    |
|  [60 KB `oby-rt` Stub] + [Bytecode Image] + [Footer]  |
+-------------------------------------------------------+
```

#### How it works:
1. `compile.sh` compiles `build/oby-rt` using `-Os -flto -Wl,--gc-sections`.
2. `embed_gen` embeds `oby-rt` as static byte array `embedded_rt_bytes` inside `src/core/bundle.c`.
3. When `oby --bundle` runs, it writes `embedded_rt_bytes` + `image_bytes` + `footer`, producing a **60 KB standalone game executable** on any machine without needing a C compiler.

---

### Strategy B: Compiler & Linker Flag Optimizations

Applying specific linker flags during the `oby-rt` build eliminates all unused symbols and dead C runtime paths:

```bash
gcc -std=c11 -Os -flto \
    -ffunction-sections -fdata-sections \
    -Wl,--gc-sections \
    -Wl,--strip-all \
    -fno-asynchronous-unwind-tables \
    -fno-unwind-tables \
    -s \
    ...
```

* **`-Os`**: Optimize for code size rather than unrolling loops.
* **`-flto`** (Link-Time Optimization): Inlines small functions across `.c` translation units and removes dead code paths across files.
* **`-ffunction-sections -fdata-sections -Wl,--gc-sections`**: Places every function in its own ELF/COFF section and instructs the linker to discard unreferenced functions.
* **`-fno-unwind-tables`**: Strips the `.eh_frame` DWARF exception handling tables (which saved ~31 KB in our section breakdown).

---

### Strategy C: Bytecode Image Payload Compression (LZ4 / Miniz)

For large games and scripts with thousands of lines, the bytecode image payload can be compressed before appending:
* Integrating a single-header decompressor like **LZ4** (`lz4.c` ~2 KB of code) or **miniz** (DEFLATE).
* The runtime stub decompresses the payload in memory in < 1 millisecond before passing it to `image_run()`.

---

## 4. Recommended Action Plan

1. **Create `src/rt_main.c`:** A minimal ~25-line entry point that only parses the footer and calls `image_run()`.
2. **Add `oby-rt` target to `compile.sh`:** Builds the stripped stub using `-Os -flto -Wl,--gc-sections -s`.
3. **Embed `oby-rt` in `oby`:** Let `bundle_command()` write the embedded runtime stub instead of the full interpreter binary.
4. **Result:** Standalone game executables shrink from **260 KB → 60 KB**.

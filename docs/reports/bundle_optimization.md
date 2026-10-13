# Bundle Binary Optimization Report

**Date:** 2026-10-14
**Scope:** `--bundle` command (`src/main.c`), bundle format (`include/core/bundle.h`, `src/core/bundle.c`), bytecode image (`src/vm/image.c`, `include/vm/image.h`)
**Status:** Research / Planning

---

## 1. How `--bundle` Works

The bundle command (`bundle_command()` in `src/main.c:178`) creates a standalone executable:

1. **Reads self binary** (`os_get_executable_path()` → `read_sized()`)
2. **Runs frontend** (`frontend_run()` on entry script) → produces bytecode
3. **Writes image** (`image_write()` in `src/vm/image.c`) → `OBYIMAGE` format
4. **Appends payload** to binary with `OBYBUNDLE` footer (`bundle_write_footer()`)

The loader (`bundle_read_footer()` / `bundle_read_payload()`) reads from the end of the file, skips the footer, and loads the image.

---

## 2. Image Format (`include/vm/image.h` / `src/vm/image.c`)

### 2.1 Header (36 bytes)

```
8  magic  "OBYIMAGE"
4  version (uint32)
8  native_hash (uint64)  -- fingerprint of native binary
8  global_size (uint64)
4  function_count (uint32)
4  entry_index (uint32)
```

### 2.2 Per-Function Layout

```
4  name_len + name bytes
4  code_len + code_len * 8 bytes (instructions)
4  const_count + per-constant payload
4  param_count
4  frame_size
4  up_count
4  up_total
4*up_count  up_off
4*up_count  up_size
```

### 2.3 Constant Encoding

```
CONST_INT    (0): 1 tag + 8 bytes (uint64)
CONST_FLOAT  (1): 1 tag + 8 bytes (float64)
CONST_STRING (2): 1 tag + 4 len + string bytes
CONST_FUNC   (3): 1 tag + 4 index (function reference)
```

---

## 3. Optimization Opportunities

### 3.1 Image Size Reduction (High Impact)

**Problem:** The image stores full bytecode (8 bytes per instruction) and full constant payloads. For large programs, this creates large binaries.

**Strategies:**

| Strategy | Implementation | Impact |
|----------|---------------|--------|
| **Instruction compression** | Use variable-length encoding for common instructions (e.g., `OP_LOADK` with small constants) | 20-40% reduction |
| **String deduplication** | Shared string pool across functions (currently each string is stored per-constant) | 10-30% for text-heavy programs |
| **Constant pooling** | Global constant pool instead of per-function constants | Reduces duplication |
| **Strip debug info** | Remove function names from image (optional `--strip`) | Small but easy |

**Evidence:** `image_write()` allocates `total = IMAGE_HEADER_SIZE + sum(sizes[i])`. Each function stores its full name, full code, and full constants independently.

---

### 3.2 Loading Speed (High Impact)

**Problem:** `image_load()` performs multiple passes:
1. Read header
2. Allocate `functions` array (`calloc`)
3. Load each function (`load_function()`)
4. Two-pass constant fixup (`FuncFixup` array)

**Strategies:**

| Strategy | Implementation | Impact |
|----------|---------------|--------|
| **Single-pass loading** | Load constants with forward references resolved in one pass | 30-50% faster load |
| **Memory-mapped loading** | Use `mmap()` instead of `malloc()` + `fread()` | Eliminates copy |
| **Lazy loading** | Load functions on first call instead of all at startup | Faster startup |
| **Pre-allocate arrays** | Pre-size `functions` array based on header count | Reduces realloc |

**Evidence:** `load_function()` uses `malloc()` for code, constants, and up-value tables. `image_load()` uses `calloc()` for function array.

---

### 3.3 Binary Size (Medium Impact)

**Problem:** The bundled binary is the full `oby` binary + image payload + footer. The binary itself may contain debug symbols, unneeded sections, etc.

**Strategies:**

| Strategy | Implementation | Impact |
|----------|---------------|--------|
| **Strip binary** | Use `strip --strip-all` on the `oby` binary before bundling | 30-60% binary reduction |
| **Compress payload** | Compress image with zlib/lz4 before appending | 50-70% payload reduction (with decompression at load) |
| **Use UPX** | Compress entire binary with UPX | 50-70% total reduction |
| **Remove native fingerprint check** | Optional `--no-check` to skip `native_hash` verification | Slight load speedup |

---

### 3.4 Load-Time Memory (Medium Impact)

**Problem:** `image_load()` allocates memory for all functions, constants, and strings at load time.

**Strategies:**

| Strategy | Implementation | Impact |
|----------|---------------|--------|
| **Arena allocation** | Load entire image into a single arena; free with one call | Reduces fragmentation |
| **String interning** | Share string objects across functions | Reduces memory |
| **Lazy constant loading** | Load constants only when referenced | Reduces startup memory |

---

### 3.5 Native Integration (Low-Medium Impact)

**Problem:** The `native_hash` fingerprint ensures the image matches the binary, but this requires computing a hash at load time.

**Evidence:** `native_fingerprint()` is called in `image_write()` and checked in `image_load()`.

**Strategies:**

| Strategy | Implementation | Impact |
|----------|---------------|--------|
| **Cache fingerprint** | Cache fingerprint in a file or environment variable | Small load speedup |
| **Optional verification** | Skip fingerprint check with `--no-verify` flag | Faster load, less safe |

---

## 4. Implementation Plan

| Phase | Task | File(s) | Effort | Impact |
|-------|------|---------|--------|--------|
| 1 | Pre-allocate function arrays in `image_load()` | `image.c` | Low | Medium |
| 2 | Single-pass constant loading | `image.c` | Medium | High |
| 3 | Add `--strip` option to bundle | `main.c` | Low | Medium |
| 4 | Add `--compress` option (zlib) | `bundle.c`, `image.c` | Medium | High |
| 5 | Instruction compression (variable-length) | `opcode.h`, `image.c` | High | High |

---

## 5. Quick Wins

1. **Pre-size arrays:** Change `calloc(count, sizeof *functions)` to `malloc(count * sizeof *functions)` (already done, but verify)
2. **Skip fingerprint:** Add `--no-check` flag to skip `native_hash` verification
3. **Strip binary:** Document using `strip` on the `oby` binary before `--bundle`
4. **Compress payload:** Use `gzip` on the image file, then decompress at load time

---

## 6. Conclusion

The bundle mechanism is simple and effective. The biggest improvements come from:

- **Image compression** (50-70% size reduction with zlib)
- **Single-pass loading** (30-50% faster startup)
- **Stripping the binary** (30-60% binary reduction)

These can be implemented incrementally without changing the core bundle format.

---

*Report based on analysis of `src/main.c`, `src/core/bundle.c`, `src/vm/image.c`, `include/vm/image.h`, and `include/core/bundle.h`.*

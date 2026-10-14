# String Optimization Report

**Updated:** 2026-10-14  
**Status:** Landed in 0.6.7 — the shipped design differs from this sketch (see
Outcome); the analysis that led there is kept below.

## Outcome (0.6.7)

What shipped is simpler and larger in effect than the selected design:

- **One allocation per String.** The bytes live in the struct's own allocation
  and the `s.buffer` view is embedded, aliasing them (`docs/string.md`). This
  replaces SSO here: a `Value` holds a `String *`, so SSO cannot remove an
  allocation, only move bytes inside one — and it needs a mode branch on every
  access. It becomes worthwhile with the frame-scoped temporaries pool.
- **Interpolation** compiles to a byte builder (`str_buf_add_*` +
  `str_buf_build`): no intermediate strings, and nothing the script cannot
  free. The `to_str` + `str_concat` chain is gone.
- **The compile path returns to baseline**: `function_free` frees the constant
  pool's strings, the codegen's working arrays are destroyed, and image
  constants are marked `STRING_F_CONST` (program-owned: `object::free` ignores
  them, like a number).
- Measured: allocations per string 2 → 1 (3 → 1 when `.buffer` is used);
  interpolation intermediates N−1 → 0; a compile+run cycle nets 0 bytes with a
  counting allocator. `tests/vm_memory_test.c` guards it.
- **Interning** is deferred: `OP_LOADK` copies a constant pointer, so it would
  save image bytes only — and it needs the program-owned marker that now
  exists.

---

## Current String Implementation

**Structure** (`include/core/string.h`):
```c
typedef struct {
    size_t length;
    size_t hash;
    char  *data;      // heap-allocated
    Array *view;      // lazy byte[] view
} String;
```

**Allocation** (`src/core/string.c`):
- `string_new_len()` → 2 `malloc` calls (String struct + data buffer)
- `string_free()` → 2 `free` calls

**Usage sites**:
- Codegen: string literals → constants in bytecode image
- Natives: `int.to_str()`, `uint.to_str()`, `read_string()`, `read_line()`, `text()`
- Image loading: constants reconstructed from image
- No GC — manual `string_free()` required

---

## Problems

| Issue | Evidence |
|-------|----------|
| **Double allocation** | Every string = 2 `malloc` (struct + data) |
| **No deduplication** | Identical literals create separate allocations |
| **Manual lifetime** | `string_free()` must be called exactly once; easy to leak |
| **No SSO** | Even 1-char strings heap-allocate |
| **VM doesn't track strings** | Stack/globals hold `String*` but VM has no string registry |

---

## Selected Design: SSO + Array + Interning

### New Structure: Embedded Array (Preferred)

```c
// include/core/string.h
typedef struct {
    size_t hash;
    union {
        struct {           // SSO: ≤23 chars (fits in Array's buffer slot)
            char buf[24];  // 24 bytes = 3 pointers
            uint8_t len;   // 0-23, 0xFF = long
        } sso;
        Array arr;         // 40 bytes: flags, len, cap, elem_size, buffer
    };
} String;  // 48 bytes (vs 32 before, but zero allocations for short strings)
```

### How It Works

| String Type | `arr.buffer` Points To | Allocations |
|-------------|------------------------|-------------|
| **Short (≤23 chars)** | `&sso.buf[0]` (inside union) | **0** (just `String` struct) |
| **Long (>23 chars)** | Heap buffer (`malloc`) | **1** (String + buffer in one `malloc`) |

### Key Insight: `Array.buffer` Is the Single Source of Truth

```c
// string_new_len():
String *string_new_len(const char *data, size_t len) {
    String *s = malloc(sizeof(String));
    s->hash = hash(data, len);
    
    if (len <= 23) {
        s->sso.len = (uint8_t)len;
        memcpy(s->sso.buf, data, len);
        s->sso.buf[len] = '\0';
        // Point Array to inline buffer
        s->arr.flags = 0;
        s->arr.length = len;
        s->arr.capacity = len;
        s->arr.size_of_element = 1;
        s->arr.buffer = s->sso.buf;
    } else {
        s->sso.len = 0xFF;
        // Allocate String + buffer in ONE malloc
        size_t total = sizeof(String) + len + 1;
        String *combined = malloc(total);
        // ... copy s to combined ...
        combined->arr.buffer = (char*)combined + sizeof(String);
        memcpy(combined->arr.buffer, data, len);
        ((char*)combined->arr.buffer)[len] = '\0';
        combined->arr.length = len;
        combined->arr.capacity = len;
        combined->arr.size_of_element = 1;
        combined->arr.flags = 0;
        return combined;
    }
    return s;
}

// string_free():
void string_free(String *s) {
    if (!s) return;
    if (s->sso.len != 0xFF) {
        free(s);  // SSO: buffer is inside struct
    } else {
        free(s->arr.buffer);  // Long: separate buffer
        free(s);
    }
}
```

### Benefits

| Aspect | Before (Array*) | Embedded Array |
|--------|-----------------|----------------|
| **Short string allocs** | 2 (String + data) | **0** |
| **Long string allocs** | 3 (String + Array + data) | **1** (String+data) |
| **Pointer indirection** | `s->arr->buffer` | `s->arr.buffer` |
| **View (`byte[]`)** | Lazy `Array*` alloc | `&s->arr` directly |
| **Struct size** | 32 bytes | 48 bytes |
| **SSO capacity** | 15 chars | **23 chars** |

### SSO Capacity Increased to 23 Chars

The union size = `sizeof(Array)` = 40 bytes. We use:
- 24 bytes for `buf` (3 pointers worth)
- 1 byte for `len`
- 7 bytes padding (or use for future flags)

**23 chars covers even more cases** (error messages, short literals, formatted numbers).

### Combined Allocation for Long Strings

```c
// Single malloc for String + buffer:
String *s = malloc(sizeof(String) + len + 1);
s->arr.buffer = (char*)s + sizeof(String);
// ... initialize Array fields ...
```

- **One `malloc`**, one `free`
- `arr.buffer` points immediately after `String` struct
- Cache-friendly: string data adjacent to metadata

### Allocation Profile

| String Type | Allocations | Freed By |
|-------------|-------------|----------|
| **Short (≤15 chars)** | **0** (stack or single `malloc` for `String` only) | `free(String)` |
| **Long (>15 chars)** | **1** (`String` + `Array` buffer in one `malloc` via `array_new()`) | `array_destroy(arr)` + `free(String)` |
| **Interned** | **0** (returns existing) | N/A (shared) |

**Key insight**: Short strings **never leak** because they have no separate buffer to free — the `String` struct itself is the only allocation.

---

## Optimization Strategies (Updated)

### 1. SSO + Embedded Array (Phase 1) — **High Impact, Low Effort** ✅ SELECTED

```c
// string_new_len():
String *string_new_len(const char *data, size_t len) {
    String *s = malloc(sizeof(String));
    s->hash = hash(data, len);
    
    if (len <= 23) {
        s->sso.len = (uint8_t)len;
        memcpy(s->sso.buf, data, len);
        s->sso.buf[len] = '\0';
        // Point Array to inline buffer
        s->arr.flags = 0;
        s->arr.length = len;
        s->arr.capacity = len;
        s->arr.size_of_element = 1;
        s->arr.buffer = s->sso.buf;
    } else {
        s->sso.len = 0xFF;
        // Allocate String + buffer in ONE malloc
        size_t total = sizeof(String) + len + 1;
        String *combined = malloc(total);
        // ... copy s to combined ...
        combined->arr.buffer = (char*)combined + sizeof(String);
        memcpy(combined->arr.buffer, data, len);
        ((char*)combined->arr.buffer)[len] = '\0';
        combined->arr.length = len;
        combined->arr.capacity = len;
        combined->arr.size_of_element = 1;
        combined->arr.flags = 0;
        return combined;
    }
    return s;
}

// string_free():
void string_free(String *s) {
    if (!s) return;
    if (s->sso.len != 0xFF) {
        free(s);  // SSO: buffer is inside struct
    } else {
        free(s->arr.buffer);  // Long: separate buffer
        free(s);
    }
}
```

- **Saves**: 1 `malloc` + 1 `free` per short string (60-80% of all strings)
- **No leak risk** for short strings — no separate buffer exists
- **Long strings**: 1 allocation instead of 3 (String + Array + buffer)
- **View**: `&s->arr` directly serves as `byte[]` view (no lazy alloc)
- **SSO capacity**: 23 chars (vs 15) — covers more cases

- **Saves**: 1 `malloc` + 1 `free` per short string (60-80% of all strings)
- **No leak risk** for short strings — no separate buffer exists
- **Long strings**: 1 allocation instead of 2 (Array owns buffer)
- **View**: `s->arr` directly serves as `byte[]` view (no lazy alloc)

---

### 2. String Interning (Phase 2) — **Medium Impact, Medium Effort** ✅ SELECTED

```c
// New: include/core/string_table.h
typedef struct {
    String **entries;
    size_t count, cap;
} StringTable;

String *string_intern(StringTable *t, const char *data, size_t len) {
    // 1. Hash lookup (use cached hash)
    // 2. If found & equal → return existing (retain if refcounted)
    // 3. Else create new (SSO or Array), insert, return
}
```

**Integration points**:
- **Codegen**: `string_intern(&global_table, literal, len)` for all literals
- **Natives**: `string_intern(&vm->string_table, ...)` for common results (`"true"`, `"false"`, `"null"`, error messages)
- **Image loading**: Intern strings when loading constants

**Deduplication targets**:
- Keywords: `"if"`, `"else"`, `"while"`, `"fn"`, `"type"`, `"return"`
- Common errors: `"type mismatch"`, `"undefined variable"`, `"index out of bounds"`
- Booleans: `"true"`, `"false"`
- Empty string: `""`

---

### 3. Copy-on-Write for Mutations (Phase 3) — **Medium Impact, Medium Effort**

Strings are **immutable** in OBY, but natives like `string_concat()` create new strings. With interning:

```c
String *string_concat(const String *a, const String *b) {
    // Fast path: if either is empty, return the other (interned)
    if (a->length == 0) return string_retain(b);
    if (b->length == 0) return string_retain(a);
    
    // Check if result already interned
    size_t combined_hash = combine_hash(a->hash, b->hash, a->length, b->length);
    String *existing = string_table_lookup_by_hash(&table, combined_hash);
    if (existing && strings_equal_concat(existing, a, b)) {
        return string_retain(existing);
    }
    
    // Create new, intern, return
    String *result = string_new_concat(a, b);
    string_table_insert(&table, result);
    return result;
}
```

**Benefit**: Repeated concatenations of same strings (e.g., in loops) reuse interned results.

---

### 4. Local Buffer for Interpolation (Phase 3) — **Low Effort, High Value**

String interpolation `"a = {x}, b = {y}"` currently allocates multiple temporaries. Instead:

```c
// In codegen for interpolated strings:
// 1. Compute total length (sum of parts + formatted values)
// 2. If ≤15 chars → build directly in SSO buffer
// 3. If ≤256 chars → use stack buffer (char buf[256]), then string_new_len()
// 4. Else → allocate Array, build in place

String *string_interpolate(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    size_t total_len = estimate_length(fmt, ap);
    va_end(ap);
    
    if (total_len <= 15) {
        // Build directly in SSO buffer
        String *s = malloc(sizeof(String));
        char *dst = s->sso.buf;
        // ... format into dst ...
        s->sso.len = (uint8_t)total_len;
        s->hash = hash(dst, total_len);
        return s;
    }
    if (total_len <= 256) {
        char buf[256];
        // ... format into buf ...
        return string_new_len(buf, total_len);  // Will use Array path
    }
    // Large: allocate Array, format directly into its buffer
    Array *arr = array_new(1);
    array_reserve(arr, total_len);
    // ... format into arr->buffer ...
    String *s = malloc(sizeof(String));
    s->arr = arr;
    s->hash = hash(arr->buffer, total_len);
    return s;
}
```

- **Eliminates** intermediate allocations for interpolation
- **SSO path** for short results (common in logging/debugging)
- **Stack buffer** for medium results (avoids heap entirely)

---

### 5. Arena Allocation for Compiler Strings (Phase 1) — **High Impact, Medium Effort**

```c
// In codegen.c, pass arena to string creation
String *string_new_arena(Arena *arena, const char *data, size_t len) {
    String *s = arena_alloc(arena, sizeof(String));
    if (len <= 15) {
        s->sso.len = (uint8_t)len;
        memcpy(s->sso.buf, data, len);
        s->sso.buf[len] = '\0';
    } else {
        // For compiler strings, we can still use arena for the buffer
        s->arr = arena_alloc(arena, sizeof(Array));
        array_init(s->arr, 1);
        array_reserve(s->arr, len);
        s->arr->length = len;
        memcpy(s->arr->buffer, data, len);
        ((char*)s->arr->buffer)[len] = '\0';
    }
    s->hash = hash(data, len);
    return s;
}
```

- **Compiler strings** (literals, error messages) live until `frontend_free()` → arena frees all at once
- **No individual `string_free()` needed** for these strings
- **Combines with interning**: interned strings can be arena-allocated

---

### 6. Stack Allocation for Ephemeral Natives (Phase 1) — **Low Effort**

```c
// In nat_int_to_str(), nat_uint_to_str(), etc.:
Value nat_int_to_str(Value *args, int argc) {
    char buf[32];
    int n = snprintf(buf, sizeof(buf), "%" PRId64, args[0].as.i);
    // Stack-allocated String struct (no malloc)
    String s = { .hash = hash(buf, n), .sso = { .len = (uint8_t)n } };
    memcpy(s.sso.buf, buf, n);
    s.sso.buf[n] = '\0';
    return val_string(&s);  // Value points to stack memory
}
```

**Safety**: Only for natives where the string is consumed immediately (printed, compared, returned to caller who copies). The VM must not store stack-allocated strings in globals/arrays/closures.

---

## Implementation Order (Revised)

| Phase | Strategy | Files | Effort | Leak Risk |
|-------|----------|-------|--------|-----------|
| 1 | **SSO + Array** (core struct) | `string.h`, `string.c` | Low | **None** for short strings |
| 1 | **Stack allocation** in natives | `numbers.c`, `input.c`, `io.c` | Low | Controlled (ephemeral only) |
| 1 | **Arena allocation** for compiler | `codegen.c`, `sema.c` | Medium | None (arena lifetime) |
| 2 | **String interning** (global table) | `string_table.c`, `codegen.c`, `vm.c` | Medium | None (shared ownership) |
| 3 | **Copy-on-write concat** | `string.c` | Medium | None |
| 3 | **Interpolation buffer** | `codegen.c` | Low | None |

---

## Quick Wins (Can Do Today)

1. **SSO + Array struct** — 32 bytes, zero allocations for short strings
2. **Stack-allocate** in `nat_int_to_str()` family — buffer already on stack
3. **Arena literals** in `codegen.c` — `string_new_arena(&fe->arena, ...)`

---

## Leak Analysis

| String Category | Lifetime | Leak Risk | Mitigation |
|-----------------|----------|-----------|------------|
| **SSO (≤15 chars)** | Any | **Impossible** — no separate buffer | N/A |
| **Long (>15 chars)** | Manual | Possible | `string_free()` required |
| **Interned** | Process | **Impossible** — shared, never freed | N/A |
| **Arena-allocated** | Compiler run | **Impossible** — freed with arena | N/A |
| **Stack-allocated** | Function call | **Impossible** — stack unwinds | Don't escape |

**Conclusion**: With SSO + interning + arena, **>90% of strings have zero leak risk**. Only long, non-interned, non-arena strings need manual `string_free()` — and those are rare (file contents, large user input).

---

## Summary

| Approach | Allocation Savings | Leak Risk | Complexity | Best For |
|----------|-------------------|-----------|------------|----------|
| **SSO + Embedded Array** | 60-80% zero alloc | **None** (short) | Low | All short strings |
| **Interning** | Deduplication | **None** (shared) | Medium | Literals, common values |
| **Arena** | 100% for compiler | **None** | Medium | Literals, error msgs |
| **Stack** | 100% for ephemeral | **None** | Low | `to_str()`, I/O |
| **Copy-on-write** | Reuse concat results | **None** | Medium | Interpolation, loops |
| **Interpolation buffer** | Avoid temporaries | **None** | Low | String formatting |

**Start with Phase 1 (SSO + Array + Stack + Arena)** — covers 80% of allocations, zero leak risk, minimal code changes.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <limits.h>
#include <inttypes.h>
#include "native/strings.h"
#include "native/native.h"
#include "core/string.h"
#include "core/array.h"
#include "util.h"

/* to_str(any) -> String : format any value as a string. */
static Value nat_to_str(Value *args, int argc) {
    (void)argc;
    Value v = args[0];
    char buf[48];
    switch (v.tag) {
        case VAL_STRING:
            return v;
        case VAL_INT: {
            int n = snprintf(buf, sizeof(buf), "%lld", (long long)v.as.i);
            if (n < 0) break;
            String *s = string_new_len(buf, (size_t)n);
            return s ? val_string(s) : val_null();
        }
        case VAL_FLOAT: {
            int n = snprintf(buf, sizeof(buf), "%g", v.as.f);
            if (n < 0) break;
            String *s = string_new_len(buf, (size_t)n);
            return s ? val_string(s) : val_null();
        }
        case VAL_BOOL: {
            String *s = string_new(v.as.b ? "true" : "false");
            return s ? val_string(s) : val_null();
        }
        case VAL_CLOSURE: {
            String *s = string_new("<closure>");
            return s ? val_string(s) : val_null();
        }
        default: {
            String *s = string_new("null");
            return s ? val_string(s) : val_null();
        }
    }
    return val_null();
}

/* str_concat(String a, String b) -> String */
static Value nat_str_concat(Value *args, int argc) {
    (void)argc;
    if (args[0].tag != VAL_STRING || args[1].tag != VAL_STRING) return val_null();
    String *s = string_concat(args[0].as.str, args[1].as.str);
    return s ? val_string(s) : val_null();
}

/* str_slice(String s, int start, int end) -> String : a copy of `s[start, end)`.
   Out-of-range bounds are clamped, so a bad slice is empty, not an error. */
static Value nat_str_slice(Value *args, int argc) {
    (void)argc;
    if (args[0].tag != VAL_STRING) return val_null();
    const String *s = args[0].as.str;
    int64_t start = args[1].as.i;
    int64_t end = args[2].as.i;
    if (start < 0) start = 0;
    if (end < start) end = start;
    if (end > (int64_t)s->length) end = (int64_t)s->length;
    String *out = string_new_len(string_data(s) + start, (size_t)(end - start));
    return out ? val_string(out) : val_null();
}

/* str_from_bytes(byte[] bytes, int start, int count) -> String : copies `count`
   bytes of the array's buffer into a fresh String. */
static Value nat_str_from_bytes(Value *args, int argc) {
    (void)argc;
    if (args[0].tag != VAL_ARRAY) return val_null();
    const Array *a = args[0].as.arr;
    int64_t start = args[1].as.i;
    int64_t count = args[2].as.i;
    if (start < 0) start = 0;
    if (count < 0) count = 0;
    if (start > (int64_t)a->length) start = (int64_t)a->length;
    if (count > (int64_t)a->length - start) count = (int64_t)a->length - start;
    String *out = string_new_len((const char *)a->buffer + start, (size_t)count);
    return out ? val_string(out) : val_null();
}

/* Copy a String's bytes into a NUL-terminated buffer for strtoll/strtod. */
static bool number_text(const Value *v, char *buf, size_t cap) {
    if (v->tag != VAL_STRING) return false;
    const String *s = v->as.str;
    if (s->length >= cap) return false;
    memcpy(buf, string_data(s), s->length);
    buf[s->length] = '\0';
    return true;
}

static bool only_space(const char *p) {
    for (; *p; p++)
        if (*p != ' ' && *p != '\t' && *p != '\n' && *p != '\r') return false;
    return true;
}

/* Decimal, `0x` hex, or `0b` binary, with an optional sign; `*end` points past
   the digits. There is no octal: `010` is ten. `strtoll` knows base 16 (and the
   `0x` prefix) but not `0b`, so binary is scanned by hand. Digit separators
   (`1_000`) are dropped; a misplaced one is not a number. */
static long long parse_int_text(char *buf, char **end) {
    /* The base is visible in the prefix, which sits after any sign. */
    const char *s = buf;
    while (*s == ' ' || *s == '\t' || *s == '\n' || *s == '\r') s++;
    if (*s == '+' || *s == '-') s++;
    int base = 10;
    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) base = 16;
    else if (s[0] == '0' && (s[1] == 'b' || s[1] == 'B')) base = 2;
    if (!strip_digit_separators(buf, base)) { *end = buf; return 0; }

    char *p = buf;
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;
    bool neg = false;
    if (*p == '+' || *p == '-') { neg = (*p == '-'); p++; }
    if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X'))
        return strtoll(buf, end, 16);
    if (p[0] == '0' && (p[1] == 'b' || p[1] == 'B')) {
        char *digits = p + 2;
        char *q = digits;
        unsigned long long v = 0;
        bool overflow = false;
        for (; *q == '0' || *q == '1'; q++) {
            if (v > (ULLONG_MAX >> 1)) overflow = true;
            else v = (v << 1) | (unsigned long long)(*q - '0');
        }
        if (q == digits) { *end = buf; return 0; }   /* `0b` with no digits */
        *end = q;
        if (overflow || v > (unsigned long long)LLONG_MAX)
            return neg ? LLONG_MIN : LLONG_MAX;      /* clamp, like strtoll */
        return neg ? -(long long)v : (long long)v;
    }
    return strtoll(buf, end, 10);
}

/* str_to_int(String s) -> int : parses the whole text (surrounding spaces are
   ignored) as decimal, `0x` hex, or `0b` binary. Not a number means 0 — the
   language has no exceptions. */
static Value nat_str_to_int(Value *args, int argc) {
    (void)argc;
    char buf[64];
    if (!number_text(&args[0], buf, sizeof(buf))) return val_int(0);
    char *end = NULL;
    long long v = parse_int_text(buf, &end);
    if (end == buf || !only_space(end)) return val_int(0);
    return val_int((int64_t)v);
}

/* str_to_float(String s) -> float : the same, via strtod. */
static Value nat_str_to_float(Value *args, int argc) {
    (void)argc;
    char buf[64];
    if (!number_text(&args[0], buf, sizeof(buf))) return val_float(0.0);
    if (!strip_digit_separators(buf, 10)) return val_float(0.0);
    char *end = NULL;
    double v = strtod(buf, &end);
    if (end == buf || !only_space(end)) return val_float(0.0);
    return val_float(v);
}

/* ------------------------------------------------------------------ */
/* Byte builders, for `${...}` interpolation. Codegen makes an `Array<byte>`
   (OP_NEWARRAY), appends each part with the `add` native that matches its
   static kind, and hands the array to `str_buf_build`, which copies the bytes
   into the result String and frees the builder. The `add` natives return the
   builder: the VM stores a native's result in its first argument's slot.
   Formatting mirrors `to_str` (%lld / PRIu32 / PRIu64 / %g, "true"/"false",
   "<closure>", "null"), so interpolation output is unchanged. */
/* ------------------------------------------------------------------ */

/* Append `n` bytes to a builder, growing geometrically. */
static bool buf_append(Array *a, const char *bytes, size_t n) {
    size_t needed = a->length + n;
    if (needed > a->capacity) {
        size_t cap = a->capacity ? a->capacity : 32;
        while (cap < needed) cap *= 2;
        if (array_reserve(a, cap) != 0) return false;
    }
    if (n) memcpy((char *)a->buffer + a->length, bytes, n);
    a->length = needed;
    return true;
}

/* str_buf_add_str(byte[], String) -> byte[] */
static Value nat_str_buf_add_str(Value *args, int argc) {
    (void)argc;
    if (args[0].tag == VAL_ARRAY && args[1].tag == VAL_STRING) {
        const String *s = args[1].as.str;
        buf_append(args[0].as.arr, string_data(s), s->length);
    }
    return args[0];
}

/* str_buf_add_int(byte[], any signed int) -> byte[] */
static Value nat_str_buf_add_int(Value *args, int argc) {
    (void)argc;
    if (args[0].tag != VAL_ARRAY) return args[0];
    char buf[48];
    int n = snprintf(buf, sizeof buf, "%" PRId64, args[1].as.i);
    if (n > 0 && (size_t)n < sizeof buf) buf_append(args[0].as.arr, buf, (size_t)n);
    return args[0];
}

/* str_buf_add_uint32(byte[], uint) -> byte[] */
static Value nat_str_buf_add_uint32(Value *args, int argc) {
    (void)argc;
    if (args[0].tag != VAL_ARRAY) return args[0];
    char buf[48];
    int n = snprintf(buf, sizeof buf, "%" PRIu32, (uint32_t)args[1].as.i);
    if (n > 0 && (size_t)n < sizeof buf) buf_append(args[0].as.arr, buf, (size_t)n);
    return args[0];
}

/* str_buf_add_uint64(byte[], uint64) -> byte[] */
static Value nat_str_buf_add_uint64(Value *args, int argc) {
    (void)argc;
    if (args[0].tag != VAL_ARRAY) return args[0];
    char buf[48];
    int n = snprintf(buf, sizeof buf, "%" PRIu64, (uint64_t)args[1].as.i);
    if (n > 0 && (size_t)n < sizeof buf) buf_append(args[0].as.arr, buf, (size_t)n);
    return args[0];
}

/* str_buf_add_float(byte[], float) -> byte[] */
static Value nat_str_buf_add_float(Value *args, int argc) {
    (void)argc;
    if (args[0].tag != VAL_ARRAY) return args[0];
    char buf[48];
    int n = snprintf(buf, sizeof buf, "%g", args[1].as.f);
    if (n > 0 && (size_t)n < sizeof buf) buf_append(args[0].as.arr, buf, (size_t)n);
    return args[0];
}

/* str_buf_add_any(byte[], any) -> byte[] : a tagged non-String part, formatted
   the way `to_str` would. */
static Value nat_str_buf_add_any(Value *args, int argc) {
    (void)argc;
    if (args[0].tag != VAL_ARRAY) return args[0];
    Array *a = args[0].as.arr;
    switch (args[1].tag) {
        case VAL_STRING: {
            const String *s = args[1].as.str;
            buf_append(a, string_data(s), s->length);
            break;
        }
        case VAL_BOOL:
            buf_append(a, args[1].as.b ? "true" : "false", args[1].as.b ? 4 : 5);
            break;
        case VAL_CLOSURE:
            buf_append(a, "<closure>", 9);
            break;
        default:   /* null, array, object, function: `to_str` prints "null" */
            buf_append(a, "null", 4);
            break;
    }
    return args[0];
}

/* The interpolation builder is compiler-owned by construction: the compiler
   creates it, the `str_buf_add_*` natives append to it, and `str_buf_build`
   copies the bytes out. One builder is kept here and reused across
   interpolations, so `${...}` costs one allocation (the result String) instead
   of three (the builder, its buffer, the result).

   Only a top-level interpolation uses it — the compiler emits a fresh array
   for a nested one (`"a${"b${c}"}d"`) — so two live interpolations never
   share it. A run that ends mid-interpolation leaves it non-empty; the next
   `str_buf_scratch` empties it, so there is no state to corrupt. */
static Array *g_scratch;

/* str_buf_scratch() -> byte[] : the reusable builder, emptied. */
static Value nat_str_buf_scratch(Value *args, int argc) {
    (void)args;
    (void)argc;
    if (!g_scratch) {
        g_scratch = array_new(1);
        if (!g_scratch) return val_null();
        g_scratch->flags |= ARRAY_F_SCRATCH;
    }
    g_scratch->length = 0;
    return val_array(g_scratch);
}

/* str_buf_build(byte[]) -> String : copies the bytes out. The compiler's
   scratch builder is emptied and kept; a nested interpolation's fresh builder
   is freed. */
static Value nat_str_buf_build(Value *args, int argc) {
    (void)argc;
    if (args[0].tag != VAL_ARRAY) return val_null();
    Array *a = args[0].as.arr;
    String *s = string_new_len(a->buffer ? (const char *)a->buffer : "", a->length);
    if (a->flags & ARRAY_F_SCRATCH) {
        a->length = 0;
    } else if (a->flags & ARRAY_F_OWNED) {
        array_free(a);
    }
    return s ? val_string(s) : val_null();
}

void strings_register_natives(void) {
    native_add("to_str", nat_to_str);
    native_add("str_concat", nat_str_concat);
    native_add("str_slice", nat_str_slice);
    native_add("str_from_bytes", nat_str_from_bytes);
    native_add("str_to_int", nat_str_to_int);
    native_add("str_to_float", nat_str_to_float);
    native_add("str_buf_add_str", nat_str_buf_add_str);
    native_add("str_buf_add_int", nat_str_buf_add_int);
    native_add("str_buf_add_uint32", nat_str_buf_add_uint32);
    native_add("str_buf_add_uint64", nat_str_buf_add_uint64);
    native_add("str_buf_add_float", nat_str_buf_add_float);
    native_add("str_buf_add_any", nat_str_buf_add_any);
    native_add("str_buf_scratch", nat_str_buf_scratch);
    native_add("str_buf_build", nat_str_buf_build);
}

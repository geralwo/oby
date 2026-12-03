#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <limits.h>
#include <inttypes.h>
#include <float.h>
#include <math.h>
#include "native/strings.h"
#include "native/native.h"
#include "core/string.h"
#include "core/array.h"
#include "core/context.h"
#include "util.h"

typedef struct { String *a, *b; } concat_args;
typedef struct { String *s; int32_t start, end; } slice_args;
typedef struct { Array *bytes; int32_t start, count; } from_bytes_args;
typedef struct { String *s; } str_args;

typedef struct { float value; } from_float_args;
typedef struct { float value; int32_t decimals; } from_float_fixed_args;

/* Nonfinite spellings are independent of the C library's formatting choices. */
static const char *float_special(float value) {
    if (isnan(value)) return "nan";
    if (isinf(value)) return signbit(value) ? "-inf" : "inf";
    return NULL;
}

/* str_from_float(float) -> String: compact, lossless float conversion. */
static void nat_str_from_float(void *args, void *result) {
    from_float_args *a = args;
    String *text = NULL;
    const char *special = float_special(a->value);
    if (special) text = string_new(special);
    else {
        char buf[48];
        for (int precision = 1; precision <= FLT_DECIMAL_DIG; ++precision) {
            int n = snprintf(buf, sizeof buf, "%.*g", precision, (double)a->value);
            if (n < 0 || (size_t)n >= sizeof buf) {
                native_error("from_float() could not format value");
                memcpy(result, &text, sizeof text);
                return;
            }
            /* Match String.to_float's strtod followed by a float conversion. */
            if ((float)strtod(buf, NULL) == a->value) {
                text = string_new_len(buf, (size_t)n);
                break;
            }
        }
    }
    if (!text) native_error("out of memory formatting float");
    memcpy(result, &text, sizeof text);
}

/* str_from_float_fixed(float, int) -> String: fixed decimal places. */
static void nat_str_from_float_fixed(void *args, void *result) {
    from_float_fixed_args *a = args;
    String *text = NULL;
    if (a->decimals < 0) native_error("from_float() requires a non-negative decimal count");
    else {
        const char *special = float_special(a->value);
        if (special) text = string_new(special);
        else {
            int n = snprintf(NULL, 0, "%.*f", (int)a->decimals, (double)a->value);
            if (n < 0 || (size_t)n > SIZE_MAX - sizeof(String) - 1) {
                native_error("from_float() formatted value is too large");
                memcpy(result, &text, sizeof text);
                return;
            }
            text = string_alloc((size_t)n);
            if (text) {
                int written = snprintf(string_data_mut(text), (size_t)n + 1,
                                       "%.*f", (int)a->decimals, (double)a->value);
                if (written != n) {
                    string_free(text);
                    text = NULL;
                    native_error("from_float() could not format value");
                    memcpy(result, &text, sizeof text);
                    return;
                }
                string_finalize(text, (size_t)n);
            }
        }
        if (!text) native_error("out of memory formatting float");
    }
    memcpy(result, &text, sizeof text);
}

/* str_concat(String a, String b) -> String */
static void nat_str_concat(void *args, void *result) {
    concat_args *a = args;
    if (!a->a || !a->b) {
        *(String **)result = NULL;
        return;
    }
    *(String **)result = string_concat(a->a, a->b);
}

/* str_slice(String s, int start, int end) -> String : a copy of `s[start, end)`.
   Out-of-range bounds are clamped, so a bad slice is empty, not an error. */
static void nat_str_slice(void *args, void *result) {
    slice_args *a = args;
    if (!a->s) { *(String **)result = NULL; return; }
    const String *s = a->s;
    int64_t start = a->start;
    int64_t end = a->end;
    if (start < 0) start = 0;
    if (start > (int64_t)s->length) start = (int64_t)s->length;
    if (end < start) end = start;
    if (end > (int64_t)s->length) end = (int64_t)s->length;
    *(String **)result = string_new_len(string_data(s) + start, (size_t)(end - start));
}

/* str_from_bytes(byte[] bytes, int start, int count) -> String : copies `count`
   bytes of the array's buffer into a fresh String. */
static void nat_str_from_bytes(void *args, void *result) {
    from_bytes_args *a = args;
    if (!a->bytes) { *(String **)result = NULL; return; }
    const Array *arr = a->bytes;
    int64_t start = a->start;
    int64_t count = a->count;
    if (start < 0) start = 0;
    if (count < 0) count = 0;
    if (start > (int64_t)arr->length) start = (int64_t)arr->length;
    if (count > (int64_t)arr->length - start) count = (int64_t)arr->length - start;
    *(String **)result = string_new_len((const char *)arr->buffer + start, (size_t)count);
}

/* Copy a String's bytes into a NUL-terminated buffer for strtoll/strtod. */
static bool number_text(const String *s, char *buf, size_t cap) {
    if (!s) return false;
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
static void nat_str_to_int(void *args, void *result) {
    str_args *a = args;
    char buf[64];
    if (!number_text(a->s, buf, sizeof(buf))) { *(int32_t *)result = 0; return; }
    char *end = NULL;
    long long v = parse_int_text(buf, &end);
    if (end == buf || !only_space(end)) { *(int32_t *)result = 0; return; }
    *(int32_t *)result = (int32_t)v;
}

/* str_to_float(String s) -> float : the same, via strtod. */
static void nat_str_to_float(void *args, void *result) {
    str_args *a = args;
    char buf[64];
    if (!number_text(a->s, buf, sizeof(buf))) { *(float *)result = 0.0f; return; }
    if (!strip_digit_separators(buf, 10)) { *(float *)result = 0.0f; return; }
    char *end = NULL;
    double v = strtod(buf, &end);
    if (end == buf || !only_space(end)) { *(float *)result = 0.0f; return; }
    *(float *)result = (float)v;
}

/* Generic decimal-to-binary64 primitive. No fixed token buffer or JSON rules.
   Strings are NUL-terminated; the explicit length rejects embedded NUL input. */
static void nat_str_to_double(void *args, void *result) {
    str_args *a = args;
    if (!a->s) { *(double *)result = 0.0; return; }
    const char *text = string_data(a->s);
    char *end = NULL;
    double value = strtod(text, &end);
    const char *limit = text + a->s->length;
    if (end == text) { *(double *)result = 0.0; return; }
    while (end < limit && (*end == ' ' || *end == '\t' || *end == '\r' || *end == '\n')) end++;
    *(double *)result = end == limit ? value : 0.0;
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

typedef struct { Array *buf; String *s; } add_str_args;
typedef struct { Array *buf; int64_t n; } add_int_args;
typedef struct { Array *buf; uint32_t u; } add_uint32_args;
typedef struct { Array *buf; uint64_t u; } add_uint64_args;
typedef struct { Array *buf; double f; } add_float_args;
typedef struct { Array *buf; Obj *v; } add_any_args;
typedef struct { Array *buf; } build_args;

/* str_buf_add_str(byte[], String) -> byte[] */
static void nat_str_buf_add_str(void *args, void *result) {
    add_str_args *a = args;
    if (a->buf && a->s) buf_append(a->buf, string_data(a->s), a->s->length);
    *(Array **)result = a->buf;
}

/* str_buf_add_int(byte[], any signed int) -> byte[] */
static void nat_str_buf_add_int(void *args, void *result) {
    add_int_args *a = args;
    if (!a->buf) { *(Array **)result = NULL; return; }
    char buf[48];
    int n = snprintf(buf, sizeof buf, "%" PRId64, a->n);
    if (n > 0 && (size_t)n < sizeof buf) buf_append(a->buf, buf, (size_t)n);
    *(Array **)result = a->buf;
}

/* str_buf_add_uint32(byte[], uint) -> byte[] */
static void nat_str_buf_add_uint32(void *args, void *result) {
    add_uint32_args *a = args;
    if (!a->buf) { *(Array **)result = NULL; return; }
    char buf[48];
    int n = snprintf(buf, sizeof buf, "%" PRIu32, a->u);
    if (n > 0 && (size_t)n < sizeof buf) buf_append(a->buf, buf, (size_t)n);
    *(Array **)result = a->buf;
}

/* str_buf_add_uint64(byte[], uint64) -> byte[] */
static void nat_str_buf_add_uint64(void *args, void *result) {
    add_uint64_args *a = args;
    if (!a->buf) { *(Array **)result = NULL; return; }
    char buf[48];
    int n = snprintf(buf, sizeof buf, "%" PRIu64, a->u);
    if (n > 0 && (size_t)n < sizeof buf) buf_append(a->buf, buf, (size_t)n);
    *(Array **)result = a->buf;
}

/* str_buf_add_float(byte[], float) -> byte[] */
static void nat_str_buf_add_float(void *args, void *result) {
    add_float_args *a = args;
    if (!a->buf) { *(Array **)result = NULL; return; }
    char buf[48];
    int n = snprintf(buf, sizeof buf, "%g", a->f);
    if (n > 0 && (size_t)n < sizeof buf) buf_append(a->buf, buf, (size_t)n);
    *(Array **)result = a->buf;
}

/* str_buf_add_any(byte[], any) -> byte[] : a tagged non-String part, formatted
   the way `to_str` would. */
static void nat_str_buf_add_any(void *args, void *result) {
    add_any_args *a = args;
    if (!a->buf) { *(Array **)result = NULL; return; }
    Array *arr = a->buf;
    if (a->v && a->v->kind == OBJ_STRING) {
        const String *s = (const String *)a->v;
        buf_append(arr, string_data(s), s->length);
    } else if (a->v && a->v->kind == OBJ_CLOSURE) {
        buf_append(arr, "<closure>", 9);
    } else {
        /* null, array, object, function: `to_str` prints "null" */
        buf_append(arr, "null", 4);
    }
    *(Array **)result = a->buf;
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
/* str_buf_scratch() -> byte[] : the reusable builder, emptied. */
static void nat_str_buf_scratch(void *args, void *result) {
    (void)args;
    RuntimeContext *context = runtime_context_current();
    if (!context->string_scratch) {
        Arena *previous = ob_arena();
        ob_set_arena(NULL); /* the cache must never live in a caller's arena */
        context->string_scratch = array_new(1);
        ob_set_arena(previous);
        if (!context->string_scratch) { *(Array **)result = NULL; return; }
        context->string_scratch->base.flags |= OBJ_F_SCRATCH;
    }
    context->string_scratch->length = 0;
    *(Array **)result = context->string_scratch;
}

/* str_buf_build(byte[]) -> String : copies the bytes out. The compiler's
   scratch builder is emptied and kept; a nested interpolation's fresh builder
   is freed. */
static void nat_str_buf_build(void *args, void *result) {
    build_args *a = args;
    if (!a->buf) { *(String **)result = NULL; return; }
    Array *arr = a->buf;
    String *s = string_new_len(arr->buffer ? (const char *)arr->buffer : "", arr->length);
    if (arr->base.flags & OBJ_F_SCRATCH) {
        arr->length = 0;
    } else if (arr->base.flags & OBJ_F_OWNED) {
        array_free(arr);
    }
    *(String **)result = s;
}

static void nat_str_from_cstr(void *args, void *result) {
    const char *pointer;
    memcpy(&pointer, args, sizeof pointer);
    String *text = NULL;
    if (!pointer) native_error("from_cstr() requires a non-null C string");
    else {
        text = string_new(pointer);
        if (!text) native_error("out of memory copying C string");
    }
    memcpy(result, &text, sizeof text);
}

static void nat_str_to_cstr(void *args, void *result) {
    String *text;
    memcpy(&text, args, sizeof text);
    const char *pointer = NULL;
    if (!text) native_error("to_cstr() requires a non-null String");
    else if (memchr(string_data(text), 0, text->length))
        native_error("to_cstr() rejects embedded NUL bytes");
    else pointer = string_data(text);
    memcpy(result, &pointer, sizeof pointer);
}

void strings_register_natives(void) {
    native_add_borrowing("str_from_float", nat_str_from_float, "(float) -> String", true);
    native_add_borrowing("str_from_float_fixed", nat_str_from_float_fixed, "(float, int) -> String", true);
    native_add_borrowing("str_from_cstr", nat_str_from_cstr, "(ref<byte>) -> String", true);
    native_add("str_to_cstr", nat_str_to_cstr, "(String) -> ref<byte>");
    native_add_borrowing("str_concat", nat_str_concat, "(String, String) -> String", true);
    native_add_borrowing("str_slice", nat_str_slice, "(String, int, int) -> String", true);
    native_add_borrowing("str_from_bytes", nat_str_from_bytes, "(byte[], int, int) -> String", true);
    native_add("str_to_int", nat_str_to_int, "(String) -> int");
    native_add("str_to_float", nat_str_to_float, "(String) -> float");
    native_add("str_to_double", nat_str_to_double, "(String) -> double");
    /* The buffer builders borrow and grow the caller's buffer in place (the
       object keeps its identity) and return it; the result is never a fresh
       allocation, so a stored-back result never double-frees. */
    native_add_borrowing("str_buf_add_str", nat_str_buf_add_str, "(byte[], String) -> byte[]", false);
    native_add_borrowing("str_buf_add_int", nat_str_buf_add_int, "(byte[], int64) -> byte[]", false);
    native_add_borrowing("str_buf_add_uint32", nat_str_buf_add_uint32, "(byte[], uint) -> byte[]", false);
    native_add_borrowing("str_buf_add_uint64", nat_str_buf_add_uint64, "(byte[], uint64) -> byte[]", false);
    native_add_borrowing("str_buf_add_float", nat_str_buf_add_float, "(byte[], double) -> byte[]", false);
    native_add_borrowing("str_buf_add_any", nat_str_buf_add_any, "(byte[], object) -> byte[]", false);
    native_add("str_buf_scratch", nat_str_buf_scratch, "() -> byte[]");
    native_add("str_buf_build", nat_str_buf_build, "(byte[]) -> String");
}

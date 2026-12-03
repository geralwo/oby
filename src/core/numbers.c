#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <inttypes.h>
#include <math.h>
#include "core/numbers.h"
#include "core/string.h"
#include "native/native.h"

typedef struct { int32_t i; } int_args;
typedef struct { int64_t i; } int64_args;
typedef struct { uint32_t u; } uint_args;
typedef struct { uint64_t u; } uint64_args;
typedef struct { double d; } double_args;
typedef struct { float f; } float_args;

/* One formatter serves `int` and `int64`: the value is 64-bit either way, so
   they print identically. */
static void int_to_str_impl(int64_t i, void *result) {
    char buf[32];
    int n = snprintf(buf, sizeof(buf), "%" PRId64, i);
    if (n < 0 || (size_t)n >= sizeof(buf)) { *(String **)result = NULL; return; }
    *(String **)result = string_new_len(buf, (size_t)n);
}

/* int_to_str(int i) -> String */
static void nat_int_to_str(void *args, void *result) {
    int_args *a = args;
    int_to_str_impl(a->i, result);
}

/* int64_to_str(int64 i) -> String */
static void nat_int64_to_str(void *args, void *result) {
    int64_args *a = args;
    int_to_str_impl(a->i, result);
}

/*
 * byte_from_int(int i) -> byte
 *
 * Truncates `i` to its low byte. This is the explicit narrowing conversion
 * behind `byte(x)`: the type system never narrows implicitly, so a constructor
 * call is how you ask for one.
 */
static void nat_byte_from_int(void *args, void *result) {
    int_args *a = args;
    *(uint8_t *)result = (uint8_t)a->i;
}

/*
 * The explicit signed <-> unsigned conversions. Crossing signedness is never
 * implicit; these natives are what `uint(x)`, `int(u)`, ... bottom out in, so
 * the sign flip happens once, in C, and the prelude constructors stay thin.
 * They wrap like `byte(300)`: the low bits, read in the target's domain.
 */
static void nat_uint_from_int(void *args, void *result) {
    int_args *a = args;
    *(uint32_t *)result = (uint32_t)a->i;
}

static void nat_uint_from_int64(void *args, void *result) {
    int64_args *a = args;
    *(uint32_t *)result = (uint32_t)a->i;
}

static void nat_uint_from_uint64(void *args, void *result) {
    uint64_args *a = args;
    *(uint32_t *)result = (uint32_t)a->u;
}

static void nat_int_from_uint(void *args, void *result) {
    uint_args *a = args;
    *(int32_t *)result = (int32_t)a->u;
}

/* int_from_float(float f) -> int: checked truncation toward zero. */
static void nat_int_from_float(void *args, void *result) {
    float_args *a = args;
    double value = a->f;
    int32_t converted = 0;
    /* Compare in double: INT32_MAX rounds up to 2^31 as a float. */
    if (!isfinite(value) || value < -2147483648.0 || value >= 2147483648.0)
        native_error("int(float) requires a finite value in the int range");
    else
        converted = (int32_t)value;
    memcpy(result, &converted, sizeof converted);
}

static void nat_int64_from_uint64(void *args, void *result) {
    uint64_args *a = args;
    *(int64_t *)result = (int64_t)a->u;   /* 64-bit sign flips are bit-identical */
}

static void nat_uint64_from_int64(void *args, void *result) {
    int64_args *a = args;
    *(uint64_t *)result = (uint64_t)a->i;
}

/*
 * uint_to_str(uint u) -> String
 * uint64_to_str(uint64 u) -> String
 *
 * Unsigned decimal formatting. The generic `to_str` sees only a boxed integer
 * and would print a high-bit value as negative, so interpolation picks these
 * by the part's static type.
 */
static void nat_uint_to_str(void *args, void *result) {
    uint_args *a = args;
    char buf[32];
    int n = snprintf(buf, sizeof(buf), "%" PRIu32, a->u);
    if (n < 0 || (size_t)n >= sizeof(buf)) { *(String **)result = NULL; return; }
    *(String **)result = string_new_len(buf, (size_t)n);
}

static void nat_uint64_to_str(void *args, void *result) {
    uint64_args *a = args;
    char buf[32];
    int n = snprintf(buf, sizeof(buf), "%" PRIu64, a->u);
    if (n < 0 || (size_t)n >= sizeof(buf)) { *(String **)result = NULL; return; }
    *(String **)result = string_new_len(buf, (size_t)n);
}

/*
 * double_to_str(double d) -> String
 *
 * Formats `d` for JSON output: the shortest of `%.15g`/`%.17g` that reads back
 * exactly. The generic `to_str` uses `%g` (six significant digits) and would
 * lose precision, while plain `%.17g` prints `0.1` as `0.10000000000000001`.
 */
static void nat_double_to_str(void *args, void *result) {
    double_args *a = args;
    char buf[32];
    double d = a->d;
    int n = snprintf(buf, sizeof(buf), "%.15g", d);
    if (n < 0 || (size_t)n >= sizeof(buf)) { *(String **)result = NULL; return; }
    if (strtod(buf, NULL) != d) {
        n = snprintf(buf, sizeof(buf), "%.17g", d);
        if (n < 0 || (size_t)n >= sizeof(buf)) { *(String **)result = NULL; return; }
    }
    *(String **)result = string_new_len(buf, (size_t)n);
}

void numbers_register_natives(void) {
    native_add_borrowing("int_to_str", nat_int_to_str, "(int) -> String", true);
    native_add_borrowing("int64_to_str", nat_int64_to_str, "(int64) -> String", true);
    native_add("byte_from_int", nat_byte_from_int, "(int) -> byte");
    native_add("uint_from_int", nat_uint_from_int, "(int) -> uint");
    native_add("uint_from_int64", nat_uint_from_int64, "(int64) -> uint");
    native_add("uint_from_uint64", nat_uint_from_uint64, "(uint64) -> uint");
    native_add("int_from_uint", nat_int_from_uint, "(uint) -> int");
    native_add("int_from_float", nat_int_from_float, "(float) -> int");
    native_add("int64_from_uint64", nat_int64_from_uint64, "(uint64) -> int64");
    native_add("uint64_from_int64", nat_uint64_from_int64, "(int64) -> uint64");
    native_add_borrowing("uint_to_str", nat_uint_to_str, "(uint) -> String", true);
    native_add_borrowing("uint64_to_str", nat_uint64_to_str, "(uint64) -> String", true);
    native_add_borrowing("double_to_str", nat_double_to_str, "(double) -> String", true);
}

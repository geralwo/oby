#include <assert.h>
#include <float.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "core/string.h"
#include "native/native.h"

static int compact, fixed;

static String *format(float value, int decimals) {
    String *text = NULL;
    if (decimals < 0) native_call(compact, &value, &text);
    else {
        struct { float value; int32_t decimals; } args = {value, decimals};
        native_call(fixed, &args, &text);
    }
    assert(!native_last_error() && text);
    assert(string_data(text)[text->length] == 0);
    assert(text->view.length == text->length);
    assert(text->hash == string_hash(text));
    return text;
}

static void expect(float value, int decimals, const char *expected) {
    String *text = format(value, decimals);
    assert(strcmp(string_data(text), expected) == 0);
    string_free(text);
}

static void roundtrip(float value) {
    String *text = format(value, -1);
    float parsed = (float)strtod(string_data(text), NULL);
    assert(parsed == value);
    if (value == 0) assert(!!signbit(parsed) == !!signbit(value));
    string_free(text);
}

int main(void) {
    native_register_std();
    compact = native_find("str_from_float");
    fixed = native_find("str_from_float_fixed");
    assert(compact >= 0 && fixed >= 0);

    expect(0.1f, -1, "0.1");
    expect(-0.0f, -1, "-0");
    expect(3.5f, 2, "3.50");
    expect(3.5f, 0, "4");
    expect(-0.0f, 2, "-0.00");
    expect(1.75f, 1, "1.8");
    expect(INFINITY, -1, "inf");
    expect(-INFINITY, -1, "-inf");
    expect(NAN, -1, "nan");
    expect(INFINITY, 2, "inf");
    expect(-INFINITY, 2, "-inf");
    expect(-NAN, 2, "nan");

    float edges[] = {0.0f, -0.0f, FLT_MIN, FLT_MAX, FLT_TRUE_MIN,
                     -FLT_TRUE_MIN, -FLT_MAX, 1.2345678f, 16777216.0f};
    for (size_t i = 0; i < sizeof edges / sizeof *edges; ++i) roundtrip(edges[i]);
    uint32_t bits = 1;
    for (int i = 0; i < 10000; ++i) {
        bits = bits * UINT32_C(1664525) + UINT32_C(1013904223);
        float value;
        memcpy(&value, &bits, sizeof value);
        if (isfinite(value)) roundtrip(value);
    }

    String *text = format(1.5f, 1000);
    assert(text->length == 1002 && strncmp(string_data(text), "1.5", 3) == 0);
    for (size_t i = 3; i < text->length; ++i) assert(string_data(text)[i] == '0');
    string_free(text);
    text = format(FLT_MAX, 100);
    assert(text->length == 140 && (float)strtod(string_data(text), NULL) == FLT_MAX);
    string_free(text);

    struct { float value; int32_t decimals; } invalid = {1.5f, -1};
    text = NULL;
    native_call(fixed, &invalid, &text);
    assert(!text && native_last_error());
    assert(strstr(native_last_error(), "non-negative decimal count"));
    invalid.value = INFINITY;
    native_call(fixed, &invalid, &text);
    assert(!text && native_last_error());
    puts("Float strings: precision, rounding, special values and invalid counts");
    return 0;
}

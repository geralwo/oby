#include <assert.h>
#include <float.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "native/native.h"

static int conversion;

static void expect(float value, int32_t expected) {
    int32_t result = 0;
    native_call(conversion, &value, &result);
    assert(!native_last_error());
    assert(result == expected);
}

static void reject(float value) {
    int32_t result = 123;
    native_call(conversion, &value, &result);
    assert(native_last_error());
    assert(strstr(native_last_error(), "finite value in the int range"));
    assert(result == 0);
}

int main(void) {
    native_register_std();
    conversion = native_find("int_from_float");
    assert(conversion >= 0);
    expect(3.9f, 3);
    expect(-3.9f, -3);
    expect(0.0f, 0);
    expect(-0.0f, 0);
    expect(FLT_TRUE_MIN, 0);
    expect(-FLT_TRUE_MIN, 0);
    expect(2147483520.0f, INT32_C(2147483520));
    expect(-2147483648.0f, INT32_MIN);
    reject(2147483648.0f);
    reject(-2147483904.0f);
    reject(FLT_MAX);
    reject(-FLT_MAX);
    reject(NAN);
    reject(INFINITY);
    reject(-INFINITY);
    expect(1.0f, 1);
    puts("Int from float: truncation, boundaries and invalid values");
    return 0;
}

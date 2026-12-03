#include <limits.h>
#include <stddef.h>
#include <string.h>
#include "sdk/native_package.h"
#include "fixture.h"
_Static_assert(sizeof(int32_t) == 4 && sizeof(double) == 8, "fixture scalar ABI");
_Static_assert(offsetof(FixturePoint, weight) == 8 && sizeof(FixturePoint) == 16, "fixture point layout");
typedef struct { void *address; } Handle;
static const NativeAbiType t_void = {NATIVE_ABI_VOID, 0, 1, NULL, 0, NULL};
static const NativeAbiType t_int = {NATIVE_ABI_SIGNED, sizeof(int32_t), _Alignof(int32_t), NULL, 0, NULL};
static const NativeAbiType t_byte = {NATIVE_ABI_UNSIGNED, 1, 1, NULL, 0, NULL};
static const NativeAbiType t_double = {NATIVE_ABI_FLOAT, sizeof(double), _Alignof(double), NULL, 0, NULL};
static const NativeAbiType t_string = {NATIVE_ABI_STRING, sizeof(void *), _Alignof(void *), NULL, 0, NULL};
static const NativeAbiType t_bytes = {NATIVE_ABI_ARRAY, sizeof(void *), _Alignof(void *), &t_byte, 0, NULL};
static const NativeAbiType t_pointer = {NATIVE_ABI_REFERENCE, sizeof(void *), _Alignof(void *), &t_void, 0, NULL};
static const NativeAbiField point_fields[] = {{offsetof(FixturePoint,id), &t_int}, {offsetof(FixturePoint,weight), &t_double}};
static const NativeAbiType t_point = {NATIVE_ABI_STRUCT, sizeof(FixturePoint), _Alignof(FixturePoint), NULL, 2, point_fields};
static const NativeAbiField handle_fields[] = {{offsetof(Handle,address), &t_pointer}};
static const NativeAbiType t_handle = {NATIVE_ABI_STRUCT, sizeof(Handle), _Alignof(Handle), NULL, 1, handle_fields};
static const NativeAbiField stats_fields[] = {
    {offsetof(FixtureStats,live), &t_int}, {offsetof(FixtureStats,created), &t_int},
    {offsetof(FixtureStats,destroyed), &t_int}, {offsetof(FixtureStats,strings_created), &t_int},
    {offsetof(FixtureStats,strings_freed), &t_int}, {offsetof(FixtureStats,wrong_thread), &t_int}
};
static const NativeAbiType t_stats = {NATIVE_ABI_STRUCT, sizeof(FixtureStats), _Alignof(FixtureStats), NULL, 6, stats_fields};
static const NativeAbiType *const point_params[] = {&t_point, &t_int};
static const NativeAbiType *const integer_params[] = {&t_int};
static const NativeAbiType *const handle_params[] = {&t_handle};
static const NativeAbiType *const label_params[] = {&t_string, &t_int};
static const NativeAbiType *const bytes_params[] = {&t_bytes};
static const NativeAbiFunction point_abi = {2, point_params, &t_point};
static const NativeAbiFunction create_abi = {1, integer_params, &t_handle};
static const NativeAbiFunction value_abi = {1, handle_params, &t_int};
static const NativeAbiFunction destroy_abi = {1, handle_params, &t_void};
static const NativeAbiFunction label_abi = {2, label_params, &t_string};
static const NativeAbiFunction sum_abi = {1, bytes_params, &t_int};
static const NativeAbiFunction invert_abi = {1, bytes_params, &t_void};
static const NativeAbiFunction stats_abi = {0, NULL, &t_stats};
static const NativeAbiFunction fail_abi = {0, NULL, &t_void};
static const char *shift(void *state, const ObyHostServicesV1 *host, void *args, void *result) {
    (void)state; (void)host;
    struct { FixturePoint point; int32_t delta; } input;
    memcpy(&input, args, sizeof input);
    FixturePoint output = fixture_shift(input.point, input.delta);
    memcpy(result, &output, sizeof output); return NULL;
}
static const char *create(void *state, const ObyHostServicesV1 *host, void *args, void *result) {
    (void)host; int32_t value; memcpy(&value, args, sizeof value);
    Handle output = {fixture_widget_create(state, value)};
    if (!output.address) return "fixture widget allocation failed";
    memcpy(result, &output, sizeof output); return NULL;
}
static const char *value(void *state, const ObyHostServicesV1 *host, void *args, void *result) {
    (void)state; (void)host; Handle handle; memcpy(&handle, args, sizeof handle);
    if (!handle.address) return "null fixture widget";
    int32_t output = fixture_widget_value(handle.address);
    memcpy(result, &output, sizeof output); return NULL;
}
static const char *destroy(void *state, const ObyHostServicesV1 *host, void *args, void *result) {
    (void)state; (void)host; (void)result; Handle handle; memcpy(&handle, args, sizeof handle);
    fixture_widget_destroy(handle.address); return NULL;
}
static const char *label(void *state, const ObyHostServicesV1 *host, void *args, void *result) {
    struct { void *text; int32_t value; } input; memcpy(&input, args, sizeof input);
    const char *data; size_t length;
    const char *error = host->string_view(host->context, input.text, &data, &length);
    if (error) return error;
    if (memchr(data, 0, length)) return "embedded NUL in fixture label";
    char *owned = fixture_label(state, data, input.value);
    if (!owned) return "fixture label allocation failed";
    void *output = NULL;
    error = host->string_create(host->context, owned, strlen(owned), &output);
    fixture_label_release(state, owned);
    if (error) { if (output) host->string_release(host->context, output); return error; }
    memcpy(result, &output, sizeof output); return NULL;
}
static const char *sum(void *state, const ObyHostServicesV1 *host, void *args, void *result) {
    (void)state; void *array; memcpy(&array, args, sizeof array);
    void *data; size_t length;
    const char *error = host->bytes_view(host->context, array, 0, &data, &length);
    if (error) return error;
    int64_t total = fixture_sum(data, length);
    if (total > INT32_MAX) return "fixture sum exceeds int";
    int32_t output = (int32_t)total; memcpy(result, &output, sizeof output); return NULL;
}
static const char *invert(void *state, const ObyHostServicesV1 *host, void *args, void *result) {
    (void)state; (void)result; void *array; memcpy(&array, args, sizeof array);
    void *data; size_t length;
    const char *error = host->bytes_view(host->context, array, OBY_NATIVE_BYTES_WRITE, &data, &length);
    if (error) return error;
    fixture_invert(data, length); return NULL;
}
static const char *stats(void *state, const ObyHostServicesV1 *host, void *args, void *result) {
    (void)host; (void)args; FixtureStats output = fixture_stats(state);
    memcpy(result, &output, sizeof output); return NULL;
}
static const char *fail(void *state, const ObyHostServicesV1 *host, void *args, void *result) {
    (void)host; (void)args; (void)result; return fixture_failure(state);
}
static const NativeAbiFunction require_abi = {1, integer_params, &t_void};
static const char *require(void *state, const ObyHostServicesV1 *host, void *args, void *result) {
    (void)state; (void)host; (void)result;
    int32_t condition; memcpy(&condition, args, sizeof condition);
    return condition ? NULL : "fixture assertion failed";
}
#define BORROW OBY_NATIVE_BORROWS_ARGUMENTS
static const ObyNativeExportV1 exports[] = {
    {"fixture_require", "(int) -> void", &require_abi, BORROW, require},
    {"fixture_shift", "(FixturePoint, int) -> FixturePoint", &point_abi, BORROW, shift},
    {"fixture_create", "(int) -> FixtureHandle", &create_abi, BORROW, create},
    {"fixture_value", "(FixtureHandle) -> int", &value_abi, BORROW, value},
    {"fixture_destroy", "(FixtureHandle) -> void", &destroy_abi, BORROW, destroy},
    {"fixture_label", "(String, int) -> String", &label_abi, BORROW | OBY_NATIVE_RETURNS_OWNED, label},
    {"fixture_sum", "(byte[]) -> int", &sum_abi, BORROW, sum},
    {"fixture_invert", "(byte[]) -> void", &invert_abi, BORROW, invert},
    {"fixture_stats", "() -> FixtureStats", &stats_abi, BORROW, stats},
    {"fixture_fail", "() -> void", &fail_abi, BORROW, fail}
};
static const char *open_package(const ObyHostServicesV1 *host, void **state) {
    (void)host; *state = fixture_session_create();
    return *state ? NULL : "fixture session allocation failed";
}
static void close_package(void *state) { fixture_session_destroy(state); }
const ObyNativePackageV1 *fixture_package_v1(void) {
    static const ObyNativePackageV1 descriptor = {
        OBY_NATIVE_SDK_VERSION, sizeof descriptor, sizeof(void *),
#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
        1,
#else
        0,
#endif
        "fixture", OBY_NATIVE_SERVICE_STRING_READ | OBY_NATIVE_SERVICE_STRING_CREATE |
        OBY_NATIVE_SERVICE_BYTES_READ | OBY_NATIVE_SERVICE_BYTES_WRITE,
        sizeof exports / sizeof exports[0], exports, open_package, close_package
    };
    return &descriptor;
}

#ifndef OBY_NATIVE_STATIC
const ObyNativePackageV1 *oby_native_package_v1(void) { return fixture_package_v1(); }
const char *oby_native_package_version_v1(void) { return "1.0.0"; }
#ifdef OBY_NATIVE_LOADER_MARKER
#include <stdio.h>
#include <stdlib.h>
__attribute__((constructor)) static void fixture_loaded(void) {
    const char *path = getenv("OBY_NATIVE_LOAD_MARKER");
    if (path && *path) { FILE *file = fopen(path, "ab"); if (file) { fputs("loaded\n", file); fclose(file); } }
}
#endif
#endif

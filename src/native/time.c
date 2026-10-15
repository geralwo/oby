#define _POSIX_C_SOURCE 200809L
#include <time.h>
#include "native/time.h"
#include "native/native.h"

/*
 * Time natives.
 *
 *   time_sleep_ms(int ms) -> void
 *   time_now_ms() -> int64
 *   time_now_us() -> int64
 *
 * `now_ms` and `now_us` read the same monotonic clock, so `now_us() / 1000`
 * is `now_ms()`: use milliseconds for pacing, microseconds for measuring.
 * The epoch is unspecified; only differences are meaningful.
 */

typedef struct { int32_t ms; } sleep_ms_args;

static void nat_sleep_ms(void *args, void *result) {
    (void)result;
    sleep_ms_args *a = args;
    if (a->ms > 0) {
        struct timespec ts;
        ts.tv_sec = a->ms / 1000;
        ts.tv_nsec = (long)(a->ms % 1000) * 1000000L;
        nanosleep(&ts, NULL);
    }
}

static void nat_now_ms(void *args, void *result) {
    (void)args;
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) { *(int64_t *)result = 0; return; }
    *(int64_t *)result = (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void nat_now_us(void *args, void *result) {
    (void)args;
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) { *(int64_t *)result = 0; return; }
    *(int64_t *)result = (int64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}

void time_register_natives(void) {
    native_add("time_sleep_ms", nat_sleep_ms, "(int) -> void");
    native_add("time_now_ms", nat_now_ms, "() -> int64");
    native_add("time_now_us", nat_now_us, "() -> int64");
}

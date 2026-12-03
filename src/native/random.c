#define _POSIX_C_SOURCE 200809L
#include <stdlib.h>
#include <time.h>
#include <string.h>
#include "core/context.h"
#include "native/random.h"
#include "native/native.h"

/*
 * ob_rand(int n) -> int
 *
 * A pseudo-random value in `0..n-1`, seeded from the clock. `n <= 0` yields 0.
 */
typedef struct { int32_t n; } rand_args;

static void nat_rand(void *args, void *result) {
    rand_args a;
    memcpy(&a, args, sizeof a);
    int32_t value = 0;
    if (a.n > 0) {
        RuntimeContext *context = runtime_context_current();
        uint64_t state = context->random_state;
        if (!state) {
            struct timespec now = {0};
            timespec_get(&now, TIME_UTC);
            state = (uint64_t)now.tv_sec ^ ((uint64_t)now.tv_nsec << 32) ^ (uintptr_t)context;
            if (!state) state = UINT64_C(0x9e3779b97f4a7c15);
        }
        state ^= state >> 12;
        state ^= state << 25;
        state ^= state >> 27;
        context->random_state = state;
        value = (int32_t)((state * UINT64_C(2685821657736338717)) % (uint32_t)a.n);
    }
    memcpy(result, &value, sizeof value);
}

void random_register_natives(void) {
    native_add("ob_rand", nat_rand, "(int) -> int");
}

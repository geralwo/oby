#define _POSIX_C_SOURCE 200809L
#include <stdlib.h>
#include <time.h>
#include "native/random.h"
#include "native/native.h"

/*
 * ob_rand(int n) -> int
 *
 * A pseudo-random value in `0..n-1`, seeded from the clock. `n <= 0` yields 0.
 */
typedef struct { int32_t n; } rand_args;

static void nat_rand(void *args, void *result) {
    rand_args *a = args;
    if (a->n <= 0) { *(int32_t *)result = 0; return; }
    *(int32_t *)result = (int32_t)(rand() % a->n);
}

void random_register_natives(void) {
    srand((unsigned)time(NULL));
    native_add("ob_rand", nat_rand, "(int) -> int");
}

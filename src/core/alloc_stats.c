#include "core/alloc_stats.h"

#ifdef OBY_ALLOC_STATS

#include <stdio.h>

_Thread_local AllocStats oby_alloc_stats;

static const char *const kNames[ALLOC_KIND_COUNT] = {
    "string", "array", "array_buf", "object", "closure", "function",
};

void alloc_stats_reset(void) {
    for (int i = 0; i < ALLOC_KIND_COUNT; i++) {
        oby_alloc_stats.count[i] = 0;
        oby_alloc_stats.bytes[i] = 0;
    }
    oby_alloc_stats.natives = 0;
}

void alloc_stats_dump(void) {
    fprintf(stderr, "alloc stats:");
    for (int i = 0; i < ALLOC_KIND_COUNT; i++) {
        fprintf(stderr, " %s %zu (%zu B)", kNames[i],
                oby_alloc_stats.count[i], oby_alloc_stats.bytes[i]);
    }
    fprintf(stderr, " natives %zu\n", oby_alloc_stats.natives);
}

#else

/* ISO C forbids an empty translation unit. */
extern int oby_alloc_stats_unused;

#endif /* OBY_ALLOC_STATS */

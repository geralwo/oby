#ifndef OBY_ALLOC_STATS_H
#define OBY_ALLOC_STATS_H

#include <stddef.h>

/*
 * Runtime allocation counters for the memory work
 * (`plans/runtime_memory.md` Phase 0). Compiled in only with
 * -DOBY_ALLOC_STATS; the default build has no counters and every macro below
 * expands to nothing.
 *
 * The counters are cumulative and count *allocation calls*; `bytes` is the
 * requested block size, so it includes the value's own header. The CLI resets
 * before `vm_run`, so its dump is the run's allocations, not the compile's;
 * `tools/alloc_probe.c` resets per phase.
 */
#ifdef OBY_ALLOC_STATS

typedef enum {
    ALLOC_STRING,     /* string_new_len / string_concat */
    ALLOC_ARRAY,      /* array_new: the struct */
    ALLOC_ARRAY_BUF,  /* array_reserve: the buffer */
    ALLOC_OBJECT,     /* object_new: the struct and its field bytes */
    ALLOC_CLOSURE,    /* closure_new: the struct and its captures */
    ALLOC_FUNC,       /* a compiled function */
    ALLOC_KIND_COUNT
} AllocKind;

typedef struct {
    size_t count[ALLOC_KIND_COUNT];
    size_t bytes[ALLOC_KIND_COUNT];
    size_t natives;   /* OP_CALLNATIVE */
} AllocStats;

extern _Thread_local AllocStats oby_alloc_stats;

void alloc_stats_reset(void);
void alloc_stats_dump(void);   /* one line, to stderr */

#define OBY_ALLOC_STAT(kind, n) \
    do { \
        oby_alloc_stats.count[kind]++; \
        oby_alloc_stats.bytes[kind] += (n); \
    } while (0)
#define OBY_ALLOC_NATIVE() (oby_alloc_stats.natives++)

#else

#define OBY_ALLOC_STAT(kind, n) ((void)0)
#define OBY_ALLOC_NATIVE() ((void)0)
#define alloc_stats_reset() ((void)0)
#define alloc_stats_dump() ((void)0)

#endif

#endif /* OBY_ALLOC_STATS_H */

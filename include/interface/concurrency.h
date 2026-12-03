#ifndef OBY_CONCURRENCY_INTERFACE_H
#define OBY_CONCURRENCY_INTERFACE_H
#include <stdint.h>

/* Conservative capabilities, independent of compiler types, VM or OS handles.
   Zero is meaningful only on a summary explicitly marked checked. */
enum {
    CONCURRENCY_GLOBAL_READ = 1u << 0,
    CONCURRENCY_GLOBAL_WRITE = 1u << 1,
    CONCURRENCY_NATIVE_UNREVIEWED = 1u << 2,
    CONCURRENCY_INDIRECT_CALL = 1u << 3,
    CONCURRENCY_BORROWED_CAPTURE = 1u << 4,
    CONCURRENCY_OWNERSHIP_REVIEW = 1u << 5,
    CONCURRENCY_REFERENCE_MEMORY = 1u << 6,
    CONCURRENCY_MAIN_THREAD = 1u << 7,
    CONCURRENCY_UNKNOWN = 1u << 8,
    CONCURRENCY_BLOCKING = 1u << 9,
    CONCURRENCY_ALL_EFFECTS = (1u << 10) - 1
};
/* Type-shape requirements, NOT evidence that a particular value is exclusive.
   INLINE (zero) carries no managed ownership/reference/callable requirements. */
enum {
    CONCURRENCY_TRANSFER_INLINE = 0,
    CONCURRENCY_TRANSFER_OWNED = 1u << 0,
    CONCURRENCY_TRANSFER_CALLABLE = 1u << 1,
    CONCURRENCY_TRANSFER_BORROWED = 1u << 2,
    CONCURRENCY_TRANSFER_UNKNOWN = 1u << 3
};
enum {
    CONCURRENCY_PARAMETER_READ = 1u << 0,
    CONCURRENCY_PARAMETER_WRITE_INLINE = 1u << 1,
    CONCURRENCY_PARAMETER_WRITE_GRAPH = 1u << 2,
    CONCURRENCY_PARAMETER_RETAIN = 1u << 3,
    CONCURRENCY_PARAMETER_RETURN_ALIAS = 1u << 4,
    CONCURRENCY_PARAMETER_CONSUME = 1u << 5,
    CONCURRENCY_PARAMETER_UNKNOWN = 1u << 6,
    CONCURRENCY_ALL_PARAMETER_EFFECTS = (1u << 7) - 1,
    CONCURRENCY_ALL_TRANSFER_REQUIREMENTS = (1u << 4) - 1
};
#endif

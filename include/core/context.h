#ifndef OBY_RUNTIME_CONTEXT_H
#define OBY_RUNTIME_CONTEXT_H

#include <stdint.h>
#include "core/arena.h"

/* Mutable execution-local core/native state. This is not an allocation owner:
   returned values retain their ordinary explicit/lexical lifetimes. One context
   may be active on only one OS thread at a time. Nested entries use a fresh
   context so callbacks cannot reset their caller's interpolation/error state. */
typedef struct RuntimeContext {
    Arena *allocation_arena;
    Array *string_scratch;
    char native_error[512];
    int io_error;
    uint64_t random_state;
    struct ContextPoisoned *poisoned;
} RuntimeContext;

void runtime_context_init(RuntimeContext *context);
RuntimeContext *runtime_context_current(void);
/* Returns the previous selection; NULL selects the thread's ambient context. */
RuntimeContext *runtime_context_exchange(RuntimeContext *context);
/* Release only context caches/debug poison, never user values or the arena. */
void runtime_context_dispose(RuntimeContext *context);

#endif

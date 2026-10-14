#include <pthread.h>
#include <stdint.h>

#include "core/stack.h"

/* One source byte can buy at most one nesting level, and a level costs a
   couple of kilobytes of stack, so this much per byte always covers the
   deepest input a file of that size can write. The floor keeps small sources
   comfortable. Neither is a limit: they size a reservation, and the parser's
   guard measures what is really left. */
#define STACK_PER_BYTE (4u * 1024)
#define STACK_FLOOR    (16u * 1024 * 1024)

typedef struct {
    void (*job)(void *);
    void *ctx;
} StackJob;

static void *stack_trampoline(void *raw) {
    StackJob *job = (StackJob *)raw;
    job->job(job->ctx);
    return NULL;
}

void stack_run(size_t source_len, void (*job)(void *), void *ctx) {
    size_t want = STACK_FLOOR;
    if (source_len <= (SIZE_MAX - STACK_FLOOR) / STACK_PER_BYTE)
        want += source_len * STACK_PER_BYTE;

    while (want >= STACK_FLOOR) {
        pthread_attr_t attr;
        if (pthread_attr_init(&attr) != 0) break;

        bool ran = false;
        if (pthread_attr_setstacksize(&attr, want) == 0) {
            StackJob pass = { job, ctx };
            pthread_t thread;
            if (pthread_create(&thread, &attr, stack_trampoline, &pass) == 0) {
                pthread_join(thread, NULL);
                ran = true;
            }
        }
        pthread_attr_destroy(&attr);
        if (ran) return;

        /* The system refused the reservation: ask for less. */
        want /= 2;
    }

    /* No thread at all: this stack, and the parser's guard. */
    job(ctx);
}

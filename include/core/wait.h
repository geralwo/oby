#ifndef OBY_WAIT_H
#define OBY_WAIT_H
#include <pthread.h>
#include <stdbool.h>
/* Internal wake event. Signals remain pending until observed; the application
   rechecks its own predicate after waking. No application mutex is acquired by
   signal, so cancellation and queue notifications share no reverse lock edge. */
typedef struct { pthread_mutex_t mutex; pthread_cond_t condition; bool signalled; } WaitEvent;
int wait_event_init(WaitEvent *event);
int wait_event_signal(WaitEvent *event);
int wait_event_wait(WaitEvent *event);
void wait_event_destroy(WaitEvent *event);
#endif

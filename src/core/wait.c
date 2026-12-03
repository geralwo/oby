#include "core/wait.h"
int wait_event_init(WaitEvent *event) {
    int status = pthread_mutex_init(&event->mutex, NULL);
    if (status) return status;
    status = pthread_cond_init(&event->condition, NULL);
    if (status) { pthread_mutex_destroy(&event->mutex); return status; }
    event->signalled = false;
    return 0;
}
int wait_event_signal(WaitEvent *event) {
    int status = pthread_mutex_lock(&event->mutex);
    if (status) return status;
    event->signalled = true;
    status = pthread_cond_broadcast(&event->condition);
    int unlock = pthread_mutex_unlock(&event->mutex);
    return status ? status : unlock;
}
int wait_event_wait(WaitEvent *event) {
    int status = pthread_mutex_lock(&event->mutex);
    if (status) return status;
    while (!event->signalled && !status) status = pthread_cond_wait(&event->condition, &event->mutex);
    if (!status) event->signalled = false;
    int unlock = pthread_mutex_unlock(&event->mutex);
    return status ? status : unlock;
}
void wait_event_destroy(WaitEvent *event) {
    pthread_cond_destroy(&event->condition);
    pthread_mutex_destroy(&event->mutex);
}

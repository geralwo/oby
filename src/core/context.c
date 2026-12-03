#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include "core/context.h"
#include "core/object.h"

static _Thread_local RuntimeContext *selected;
static _Thread_local RuntimeContext ambient;
static pthread_once_t ambient_cleanup_once = PTHREAD_ONCE_INIT;
static pthread_key_t ambient_key;
static bool ambient_key_ready;
static _Thread_local bool ambient_key_set;

static void cleanup_ambient(void) { runtime_context_dispose(&ambient); }
static void cleanup_thread_ambient(void *context) { runtime_context_dispose(context); }
static void register_cleanup(void) {
    ambient_key_ready = pthread_key_create(&ambient_key, cleanup_thread_ambient) == 0;
    atexit(cleanup_ambient);
}

void runtime_context_init(RuntimeContext *context) { memset(context, 0, sizeof *context); }

RuntimeContext *runtime_context_current(void) {
    if (selected) return selected;
    pthread_once(&ambient_cleanup_once, register_cleanup);
    if (ambient_key_ready && !ambient_key_set)
        ambient_key_set = pthread_setspecific(ambient_key, &ambient) == 0;
    return &ambient;
}

RuntimeContext *runtime_context_exchange(RuntimeContext *context) {
    RuntimeContext *previous = selected;
    selected = context;
    return previous;
}

void runtime_context_dispose(RuntimeContext *context) {
    if (!context) return;
    RuntimeContext *previous = runtime_context_exchange(context);
    if (context->string_scratch) {
        Array *scratch = context->string_scratch;
        context->string_scratch = NULL;
        scratch->base.flags &= (uint8_t)~OBJ_F_SCRATCH;
        array_destroy(scratch);
    }
    ob_flush_poison();
    context->allocation_arena = NULL;
    runtime_context_exchange(previous);
}

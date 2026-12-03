#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include "core/context.h"
#include "core/drop.h"
#include "native/io.h"
#include "native/native.h"

#define WORKERS 8
typedef struct {
    int number;
    pthread_barrier_t *barrier;
    DropSchema *schema;
    int32_t random[4];
} Worker;

static void identity(void *input, void *output) { memmove(output, input, sizeof(int32_t)); }

static void *worker_main(void *argument) {
    Worker *worker = argument;
    RuntimeContext context;
    runtime_context_init(&context);
    RuntimeContext *previous = runtime_context_exchange(&context);
    Arena arena;
    arena_init(&arena);
    ob_set_arena(&arena);
    /* All threads race the first standard initialization deliberately. The
       process registry must not borrow this worker's temporary arena. */
    NativeCatalog original = native_catalog();
    assert(original.count && original.items);
    const NativeDecl *original_items = original.items;
    const char *first_name = original.items[0].name;
    for (int i = 0; i < 32; i++) {
        char name[64], expected[64];
        snprintf(name, sizeof name, "context_worker_%d_%d", worker->number, i);
        strcpy(expected, name);
        assert(native_add(name, identity, "(int) -> int"));
        memset(name, 'x', strlen(name)); /* registration owns its name copy */
        int id = native_find(expected);
        assert(id >= 0 && !strcmp(native_name(id), expected));
        int32_t input = i, output = -1;
        native_call(id, &input, &output);
        assert(output == input);
        assert(native_catalog().count >= original.count);
    }
    assert(original.items == original_items && !strcmp(original.items[0].name, first_name));
    Array *scratch = NULL;
    native_call(native_find("str_buf_scratch"), NULL, &scratch);
    assert(scratch && !(scratch->base.flags & OBJ_F_ARENA));
    unsigned char byte = (unsigned char)worker->number;
    assert(array_push(scratch, &byte) == 0);
    Obj *temporary = ob_alloc(OBJ_OBJECT, sizeof(Obj) + 32);
    assert(temporary && (temporary->flags & OBJ_F_ARENA));
    context.random_state = 1234567; /* independent equal seeds give equal streams */
    int32_t bound = 100000;
    for (int i = 0; i < 4; i++) native_call(native_find("ob_rand"), &bound, &worker->random[i]);
    char message[64];
    snprintf(message, sizeof message, "worker error %d", worker->number);
    native_error(message);
    errno = EINVAL + worker->number;
    assert(io_fail_i32() == -1);
    pthread_barrier_wait(worker->barrier);
    assert(!strcmp(native_last_error(), message));
    assert(runtime_context_current()->io_error == EINVAL + worker->number);
    assert(context.string_scratch == scratch && scratch->length == 1 &&
           *(unsigned char *)scratch->buffer == byte);
    assert(ob_arena() == &arena);
    for (int i = 0; i < 1000; i++) drop_schema_release(drop_schema_retain(worker->schema));
    runtime_context_dispose(&context);
    runtime_context_exchange(previous);
    arena_free(&arena);
    return NULL;
}

static void *ambient_worker(void *unused) {
    (void)unused;
    Array *scratch = NULL;
    native_call(native_find("str_buf_scratch"), NULL, &scratch);
    assert(scratch);
    unsigned char byte = 42;
    assert(array_push(scratch, &byte) == 0);
    /* The ambient thread-context destructor releases the cache on pthread exit. */
    return NULL;
}

int main(void) {
    pthread_barrier_t barrier;
    assert(pthread_barrier_init(&barrier, NULL, WORKERS) == 0);
    DropSchema *schema = drop_schema_new();
    assert(schema);
    pthread_t threads[WORKERS];
    Worker workers[WORKERS];
    for (int i = 0; i < WORKERS; i++) {
        workers[i] = (Worker){.number = i, .barrier = &barrier, .schema = schema};
        assert(pthread_create(&threads[i], NULL, worker_main, &workers[i]) == 0);
    }
    for (int i = 0; i < WORKERS; i++) assert(pthread_join(threads[i], NULL) == 0);
    for (int i = 1; i < WORKERS; i++) assert(!memcmp(workers[0].random, workers[i].random, sizeof workers[0].random));
    assert(atomic_load(&schema->refs) == 1);
    drop_schema_release(schema);
    pthread_barrier_destroy(&barrier);
    assert(pthread_create(&threads[0], NULL, ambient_worker, NULL) == 0);
    assert(pthread_join(threads[0], NULL) == 0);
    RuntimeContext first, second;
    runtime_context_init(&first);
    runtime_context_init(&second);
    RuntimeContext *previous = runtime_context_exchange(&first);
    native_error("first");
    assert(runtime_context_exchange(&second) == &first && !native_last_error());
    native_error("second");
    assert(runtime_context_exchange(&first) == &second && !strcmp(native_last_error(), "first"));
    runtime_context_dispose(&second);
    assert(runtime_context_current() == &first && !strcmp(native_last_error(), "first"));
    runtime_context_dispose(&first);
    runtime_context_exchange(previous);
    puts("runtime contexts isolate arenas, errors, scratch, random streams and registry publication across threads");
    return 0;
}

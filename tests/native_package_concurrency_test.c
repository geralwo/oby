#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "native/package.h"

typedef struct {
    pthread_mutex_t mutex;
    pthread_cond_t condition;
    bool ready, released;
    pthread_barrier_t *barrier;
    NativeBinding binding;
    int32_t count;
    char error[128];
} State;
typedef struct { int32_t operation, value; } Arguments;
static State *opened[2];
static unsigned opened_count;
static const char *open_state(const ObyHostServicesV1 *services, void **output) {
    (void)services;
    State *state = calloc(1, sizeof *state);
    assert(state && opened_count < 2);
    assert(!pthread_mutex_init(&state->mutex, NULL) && !pthread_cond_init(&state->condition, NULL));
    opened[opened_count++] = state;
    *output = state;
    return NULL;
}
static void close_state(void *value) {
    State *state = value;
    pthread_mutex_destroy(&state->mutex);
    pthread_cond_destroy(&state->condition);
    free(state);
}
static const char *work(void *value, const ObyHostServicesV1 *services, void *input, void *output) {
    (void)services;
    State *state = value;
    Arguments args;
    memcpy(&args, input, sizeof args);
    int32_t result = args.value;
    switch (args.operation) {
    case 0: result = ++state->count; break;
    case 1:
        pthread_mutex_lock(&state->mutex);
        state->ready = true;
        pthread_cond_signal(&state->condition);
        while (!state->released) pthread_cond_wait(&state->condition, &state->mutex);
        pthread_mutex_unlock(&state->mutex);
        break;
    case 2: {
        int32_t untouched = 777;
        const char *error = state->binding.invoke(&state->binding, &args, &untouched);
        assert(error && strstr(error, "already active") && untouched == 777);
        break;
    }
    case 3:
        snprintf(state->error, sizeof state->error, "package error %d", args.value);
        return state->error;
    case 4: pthread_barrier_wait(state->barrier); break;
    default: assert(false);
    }
    memcpy(output, &result, sizeof result);
    return NULL;
}
static const NativeAbiType integer = {NATIVE_ABI_SIGNED, 4, 4, NULL, 0, NULL};
static const NativeAbiType *const parameters[] = {&integer, &integer};
static const NativeAbiFunction abi = {2, parameters, &integer};
static const ObyNativeExportV1 exports[] = {{"work", "(int, int) -> int", &abi, OBY_NATIVE_BORROWS_ARGUMENTS, work}};
static const ObyNativePackageV1 descriptor = {
    OBY_NATIVE_SDK_VERSION, sizeof descriptor, sizeof(void *), 1,
    "concurrency", 0, 1, exports, open_state, close_state
};
typedef struct { NativeBinding binding; Arguments args; int32_t expected; bool error; } Call;
static void *invoke(void *value) {
    Call *call = value;
    int32_t result = -1;
    const char *error = call->binding.invoke(&call->binding, &call->args, &result);
    if (call->error) {
        assert(error && !strcmp(error, "package error 202") && result == -1);
    } else assert(!error && result == call->expected);
    return NULL;
}
int main(void) {
    char error[512];
    NativePackageInstance *a = native_package_create(&descriptor, native_package_services(), error, sizeof error);
    NativePackageInstance *b = native_package_create(&descriptor, native_package_services(), error, sizeof error);
    assert(a && b);
    NativeCatalog catalog = native_package_catalog(a);
    NativeBinding bindings[2];
    const NativeHost *host = native_package_host(a);
    bindings[0] = host->resolve(host->context, &catalog.items[0]);
    host = native_package_host(b);
    bindings[1] = host->resolve(host->context, &catalog.items[0]);
    assert(bindings[0].invoke && bindings[1].invoke);
    opened[0]->binding = bindings[0]; opened[1]->binding = bindings[1];

    Call held = {bindings[0], {1, 42}, 42, false};
    pthread_t worker;
    assert(!pthread_create(&worker, NULL, invoke, &held));
    pthread_mutex_lock(&opened[0]->mutex);
    while (!opened[0]->ready) pthread_cond_wait(&opened[0]->condition, &opened[0]->mutex);
    pthread_mutex_unlock(&opened[0]->mutex);
    Arguments input = {0, 0};
    int32_t output = 777;
    const char *busy = bindings[0].invoke(&bindings[0], &input, &output);
    assert(busy && strstr(busy, "already active") && output == 777);
    pthread_mutex_lock(&opened[0]->mutex);
    opened[0]->released = true;
    pthread_cond_signal(&opened[0]->condition);
    pthread_mutex_unlock(&opened[0]->mutex);
    assert(!pthread_join(worker, NULL));
    assert(!bindings[0].invoke(&bindings[0], &input, &output) && output == 1);
    input = (Arguments){2, 42};
    assert(!bindings[0].invoke(&bindings[0], &input, &output) && output == 42);

    input = (Arguments){3, 101};
    const char *preserved = bindings[0].invoke(&bindings[0], &input, &output);
    assert(preserved && !strcmp(preserved, "package error 101"));
    Call failure = {bindings[0], {3, 202}, 0, true};
    assert(!pthread_create(&worker, NULL, invoke, &failure) && !pthread_join(worker, NULL));
    assert(!strcmp(preserved, "package error 101"));
    input = (Arguments){0, 0};
    assert(!bindings[0].invoke(&bindings[0], &input, &output) && output == 2);

    pthread_barrier_t overlap;
    assert(!pthread_barrier_init(&overlap, NULL, 2));
    opened[0]->barrier = opened[1]->barrier = &overlap;
    Call parallel[2] = {{bindings[0], {4, 17}, 17, false}, {bindings[1], {4, 23}, 23, false}};
    pthread_t workers[2];
    assert(!pthread_create(&workers[0], NULL, invoke, &parallel[0]));
    assert(!pthread_create(&workers[1], NULL, invoke, &parallel[1]));
    assert(!pthread_join(workers[0], NULL) && !pthread_join(workers[1], NULL));
    pthread_barrier_destroy(&overlap);
    native_package_destroy(a); native_package_destroy(b);
    puts("SDK instances reject overlapping/reentrant calls, permit independent overlap and isolate copied errors");
    return 0;
}

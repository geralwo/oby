#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "fixture.h"
struct FixtureSession { FixtureStats stats; pthread_t creator; char error[80]; };
struct FixtureWidget { FixtureSession *session; int32_t value; };
static int sessions;
static void thread_check(FixtureSession *session) {
    if (!pthread_equal(session->creator, pthread_self())) session->stats.wrong_thread++;
}
FixtureSession *fixture_session_create(void) {
    FixtureSession *session = calloc(1, sizeof *session);
    if (session) { session->creator = pthread_self(); sessions++; }
    return session;
}
void fixture_session_destroy(FixtureSession *session) { if (session) { sessions--; free(session); } }
int fixture_sessions_alive(void) { return sessions; }
FixturePoint fixture_shift(FixturePoint point, int32_t delta) {
    point.id += delta; point.weight += 0.5; return point;
}
FixtureWidget *fixture_widget_create(FixtureSession *session, int32_t value) {
    thread_check(session);
    FixtureWidget *widget = malloc(sizeof *widget);
    if (!widget) return NULL;
    widget->session = session; widget->value = value;
    session->stats.live++; session->stats.created++;
    return widget;
}
int32_t fixture_widget_value(FixtureWidget *widget) { thread_check(widget->session); return widget->value; }
void fixture_widget_destroy(FixtureWidget *widget) {
    if (!widget) return;
    thread_check(widget->session);
    widget->session->stats.live--; widget->session->stats.destroyed++;
    free(widget);
}
char *fixture_label(FixtureSession *session, const char *prefix, int32_t value) {
    thread_check(session);
    int size = snprintf(NULL, 0, "%s:%d", prefix, value);
    if (size < 0) return NULL;
    char *result = malloc((size_t)size + 1);
    if (result) { snprintf(result, (size_t)size + 1, "%s:%d", prefix, value); session->stats.strings_created++; }
    return result;
}
void fixture_label_release(FixtureSession *session, char *text) {
    if (text) { thread_check(session); session->stats.strings_freed++; free(text); }
}
int64_t fixture_sum(const unsigned char *data, size_t size) {
    int64_t total = 0; for (size_t i = 0; i < size; i++) total += data[i]; return total;
}
void fixture_invert(unsigned char *data, size_t size) { for (size_t i = 0; i < size; i++) data[i] ^= 255; }
FixtureStats fixture_stats(FixtureSession *session) { thread_check(session); return session->stats; }
const char *fixture_failure(FixtureSession *session) {
    snprintf(session->error, sizeof session->error, "fixture deliberate failure after %d creates", session->stats.created);
    return session->error;
}

FixtureNested fixture_nested(FixtureNested value, double delta, uint64_t marker) {
    value.point.weight += delta; value.marker = marker; return value;
}
int64_t fixture_mix(int32_t a, double b, uint64_t c, float d, unsigned char e) {
    return a + (int64_t)b + (int64_t)c + (int64_t)d + e;
}
void fixture_store(int32_t *value, int32_t delta) { *value += delta; }
void fixture_rebind(int32_t **slot, int32_t *value) { *slot = value; }
unsigned char fixture_small(unsigned char value) { return (unsigned char)(value + 1); }
float fixture_float(float value) { return value + 0.5f; }
const char *fixture_null_string(void) { return NULL; }

#ifdef OBY_FOREIGN_MARKER
__attribute__((constructor)) static void fixture_loaded(void) {
    const char *path = getenv("OBY_NATIVE_LOAD_MARKER");
    if (path && *path) { FILE *file = fopen(path, "ab"); if (file) { fputs("loaded\n", file); fclose(file); } }
}
#endif

char *fixture_text(const char *value) {
    size_t length = strlen(value) + 1;
    char *result = malloc(length);
    if (result) memcpy(result, value, length);
    return result;
}
void fixture_text_release(char *value) { free(value); }

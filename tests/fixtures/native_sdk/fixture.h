#ifndef OBY_C_FIXTURE_H
#define OBY_C_FIXTURE_H
#include <stddef.h>
#include <stdint.h>
typedef struct FixtureSession FixtureSession;
typedef struct FixtureWidget FixtureWidget;
typedef struct { int32_t id; double weight; } FixturePoint;
typedef struct { int32_t live, created, destroyed, strings_created, strings_freed, wrong_thread; } FixtureStats;
FixtureSession *fixture_session_create(void);
void fixture_session_destroy(FixtureSession *session);
int fixture_sessions_alive(void);
FixturePoint fixture_shift(FixturePoint point, int32_t delta);
FixtureWidget *fixture_widget_create(FixtureSession *session, int32_t value);
int32_t fixture_widget_value(FixtureWidget *widget);
void fixture_widget_destroy(FixtureWidget *widget);
char *fixture_label(FixtureSession *session, const char *prefix, int32_t value);
void fixture_label_release(FixtureSession *session, char *text);
int64_t fixture_sum(const unsigned char *data, size_t size);
void fixture_invert(unsigned char *data, size_t size);
FixtureStats fixture_stats(FixtureSession *session);
const char *fixture_failure(FixtureSession *session);
typedef struct { FixturePoint point; uint64_t marker; } FixtureNested;
FixtureNested fixture_nested(FixtureNested value, double delta, uint64_t marker);
int64_t fixture_mix(int32_t a, double b, uint64_t c, float d, unsigned char e);
void fixture_store(int32_t *value, int32_t delta);
void fixture_rebind(int32_t **slot, int32_t *value);
unsigned char fixture_small(unsigned char value);
float fixture_float(float value);
const char *fixture_null_string(void);
char *fixture_text(const char *value);
void fixture_text_release(char *value);
#endif

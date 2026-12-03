#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include "native/package.h"
#include "fixtures/native_sdk/fixture.h"
extern const ObyNativePackageV1 *fixture_package_v1(void);
void *__real_calloc(size_t count, size_t size);
static size_t fail_at = SIZE_MAX, position;
void *__wrap_calloc(size_t count, size_t size) {
    if (position++ == fail_at) return NULL;
    return __real_calloc(count, size);
}
int main(void) {
    char error[256];
    for (size_t i = 0; i < 5; i++) {
        position = 0; fail_at = i;
        NativePackageInstance *instance = native_package_create(fixture_package_v1(),
            native_package_services(), error, sizeof error);
        fail_at = SIZE_MAX;
        if ((i < 4 && (instance || !error[0])) || (i == 4 && !instance)) {
            fprintf(stderr, "unexpected allocation result at %zu\n", i); return 1;
        }
        native_package_destroy(instance);
        if (fixture_sessions_alive()) return 1;
    }
    puts("package allocation failures release partial tables and library contexts");
    return 0;
}

#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "native/foreign.h"
#include "native/package.h"
#include "util.h"
#include "json.h"
#include "../tests/fixtures/native_sdk/fixture.h"
extern const ObyNativePackageV1 *fixture_package_v1(void);
static struct json_value_s *member(struct json_value_s *v, const char *key) {
    struct json_object_s *o = json_value_as_object(v);
    for (struct json_object_element_s *e = o->start; e; e = e->next)
        if (!strcmp(e->name->string,key)) return e->value;
    return NULL;
}
static NativeBinding bind(const NativeHost *host, NativeCatalog catalog) {
    int i = native_catalog_find(&catalog,"fixture_shift");
    return i < 0 ? (NativeBinding){0} : host->resolve(host->context,&catalog.items[i]);
}
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC,&t); return t.tv_sec + t.tv_nsec * 1e-9; }
static void bench(const char *name, NativeBinding binding) {
    const size_t iterations = 2000000;
    struct { FixturePoint point; int32_t delta; } input = {{40,2.5},2};
    FixturePoint result; uint64_t checksum = 0;
    double start = now();
    for (size_t i = 0; i < iterations; i++) {
        const char *error = binding.invoke(&binding,&input,&result);
        if (error) { fprintf(stderr,"%s\n",error); exit(1); }
        checksum += (uint32_t)result.id;
    }
    double seconds = now() - start;
    if (checksum != UINT64_C(84000000) || result.weight != 3.0) exit(1);
    printf("%s %.9f %.3f %llu\n",name,seconds,seconds*1e9/iterations,(unsigned long long)checksum);
}
int main(void) {
    size_t size; unsigned char *data=read_file_sized("tests/fixtures/native_ffi/package.json",&size);
    if (!data) return 1;
    struct json_value_s *json=json_parse(data,size); free(data);
    if (!json) return 1;
    char error[512];
    NativeForeign *foreign=native_foreign_read(member(json,"types"),member(json,"exports"),error,sizeof error);
    free(json);
    if (!foreign || !native_foreign_load(foreign,"build/ffi-bench/lib/libfixture.so",error,sizeof error)) { fprintf(stderr,"%s\n",error); return 1; }
    NativePackageInstance *sdk=native_package_create(fixture_package_v1(),native_package_services(),error,sizeof error);
    if (!sdk) return 1;
    NativeBinding direct=bind(native_package_host(sdk),native_package_catalog(sdk));
    NativeBinding ffi=bind(native_foreign_host(foreign),native_foreign_catalog(foreign));
    if (!direct.invoke || !ffi.invoke) return 1;
    bench("adapter",direct); bench("libffi",ffi);
    native_package_destroy(sdk); native_foreign_free(foreign);
    return 0;
}

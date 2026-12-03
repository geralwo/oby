#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "native/foreign.h"
#include "core/string.h"
#include "util.h"
#include "json.h"
#include "fixtures/native_sdk/fixture.h"

#ifndef FIXTURE_LIBRARY_PATH
#define FIXTURE_LIBRARY_PATH "build/native-ffi-test/libfixture.so"
#endif
void *__real_malloc(size_t size);
void *__real_calloc(size_t count, size_t size);
void *__real_realloc(void *pointer, size_t size);
static size_t fail_at = SIZE_MAX, calls;
static bool fail(void) { return fail_at != SIZE_MAX && calls++ == fail_at; }
void *__wrap_malloc(size_t n) { return fail() ? NULL : __real_malloc(n); }
void *__wrap_calloc(size_t n, size_t s) { return fail() ? NULL : __real_calloc(n, s); }
void *__wrap_realloc(void *p, size_t n) { return fail() ? NULL : __real_realloc(p, n); }
static struct json_value_s *member(struct json_value_s *v, const char *name) {
    struct json_object_s *o = json_value_as_object(v);
    for (struct json_object_element_s *e = o->start; e; e = e->next)
        if (!strcmp(e->name->string, name)) return e->value;
    return NULL;
}
static NativeBinding binding(NativeForeign *foreign, const char *name) {
    NativeCatalog catalog = native_foreign_catalog(foreign);
    int index = native_catalog_find(&catalog, name);
    const NativeHost *host = native_foreign_host(foreign);
    if (index < 0) return (NativeBinding){0};
    return host->resolve(host->context, &catalog.items[index]);
}
#define CHECK(c) do { if (!(c)) { fprintf(stderr,"FAIL line %d: %s\n",__LINE__,#c); return 1; } } while (0)
int main(void) {
    size_t length; unsigned char *data = read_file_sized("tests/fixtures/native_ffi/package.json", &length);
    CHECK(data);
    struct json_value_s *json = json_parse(data, length);
    free(data); CHECK(json);
    char error[512]; size_t refused = 0;
    for (size_t i = 0; i < 128; i++) {
        fail_at = i; calls = 0;
        NativeForeign *partial = native_foreign_read(member(json,"types"),member(json,"exports"),error,sizeof error);
        fail_at = SIZE_MAX;
        if (partial) { native_foreign_free(partial); break; }
        refused++;
    }
    CHECK(refused && refused < 128);
    NativeForeign *foreign = native_foreign_read(member(json,"types"),member(json,"exports"),error,sizeof error);
    free(json); CHECK(foreign);
    CHECK(native_foreign_load(foreign,FIXTURE_LIBRARY_PATH,error,sizeof error));
    NativeBinding create = binding(foreign,"fixture_session_create");
    NativeBinding label = binding(foreign,"fixture_label");
    NativeBinding stats = binding(foreign,"fixture_stats");
    NativeBinding destroy = binding(foreign,"fixture_session_destroy");
    CHECK(create.invoke && label.invoke && stats.invoke && destroy.invoke);
    void *session = NULL; CHECK(!create.invoke(&create,NULL,&session) && session);
    String *prefix = string_new("test"); CHECK(prefix);
    NativeBinding text = binding(foreign,"fixture_text"); CHECK(text.invoke);
    String *text_result = NULL; fail_at = 0; calls = 0;
    const char *text_failure = text.invoke(&text,&prefix,&text_result);
    fail_at = SIZE_MAX;
    CHECK(text_failure && strstr(text_failure,"memory") && !text_result);
    CHECK(!text.invoke(&text,&prefix,&text_result));
    CHECK(text_result && !strcmp(string_data(text_result),"test"));
    string_free(text_result);
    struct { void *session; String *prefix; int32_t number; } args = {session,prefix,42};
    /* A failed Oby allocation must still release the owned upstream C string. */
    String *result = NULL; fail_at = 0; calls = 0;
    const char *failure = label.invoke(&label,&args,&result);
    fail_at = SIZE_MAX;
    CHECK(failure && strstr(failure,"memory") && !result);
    FixtureStats observed;
    CHECK(!stats.invoke(&stats,&session,&observed));
    CHECK(observed.strings_created == 1 && observed.strings_freed == 1);
    CHECK(!label.invoke(&label,&args,&result));
    CHECK(result && !strcmp(string_data(result),"test:42"));
    string_free(result); string_free(prefix);
    CHECK(!stats.invoke(&stats,&session,&observed));
    CHECK(observed.strings_created == 2 && observed.strings_freed == 2 && !observed.wrong_thread);
    CHECK(!destroy.invoke(&destroy,&session,NULL));
    native_foreign_free(foreign);
    /* A large by-value argument takes the bounded heap scratch path. Test
       allocation and conversion failures before/after entering upstream C. */
    char *description = malloc(50000); CHECK(description);
    size_t used = (size_t)sprintf(description,"{\"types\":{\"LargeScratch\":{\"size\":4800,\"alignment\":8,\"fields\":[");
    for (size_t i = 0; i < 600; i++) used += (size_t)sprintf(description+used,"%s{\"type\":\"double\",\"offset\":%zu}",i?",":"",i*8);
    used += (size_t)sprintf(description+used,"]}},\"exports\":[{\"name\":\"large_scratch_probe\",\"signature\":\"(LargeScratch, String) -> String\",\"parameters\":[\"LargeScratch\",\"String\"],\"result\":\"String\"},{\"name\":\"large_scratch_calls\",\"signature\":\"() -> int\",\"parameters\":[],\"result\":\"int\"}]}");
    json=json_parse(description,used);free(description);CHECK(json);
    foreign=native_foreign_read(member(json,"types"),member(json,"exports"),error,sizeof error);
    free(json);CHECK(foreign && native_foreign_load(foreign,FIXTURE_LIBRARY_PATH,error,sizeof error));
    NativeBinding probe=binding(foreign,"large_scratch_probe"), seen=binding(foreign,"large_scratch_calls");
    CHECK(probe.invoke && seen.invoke);
    struct { double values[600]; String *text; } large_args = {{0},NULL};
    large_args.values[599]=42;large_args.text=string_new("large");CHECK(large_args.text);
    for(size_t step=0;step<2;step++) {
        result=NULL;fail_at=step;calls=0;failure=probe.invoke(&probe,&large_args,&result);fail_at=SIZE_MAX;
        CHECK(failure && strstr(failure,"memory") && !result);
    }
    String *saved=large_args.text;large_args.text=NULL;
    CHECK(probe.invoke(&probe,&large_args,&result));large_args.text=saved;
    CHECK(!probe.invoke(&probe,&large_args,&result) && result && !strcmp(string_data(result),"large"));
    int32_t called=0;CHECK(!seen.invoke(&seen,NULL,&called) && called==2);
    string_free(result);string_free(large_args.text);native_foreign_free(foreign);
    printf("libffi host: metadata allocation failures (%zu), owned String failure cleanup and caller-thread calls\n",refused);
    return 0;
}

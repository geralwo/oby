#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "compiler/frontend.h"
#include "native/native.h"

static void rejects(const char *source, const char *reason) {
    Frontend f;
    frontend_init(&f); f.natives = native_catalog(); diag_set_capture(&f.diag, true);
    bool ok = frontend_run(&f, "shared-invalid.oby", strdup(source));
    bool found = false;
    for (size_t i = 0; i < array_length(f.diag.entries); i++)
        if (strstr(((DiagEntry *)array_get(f.diag.entries, i))->message, reason)) found = true;
    if (ok || !found) {
        fprintf(stderr, "expected %s in %s\n", reason, source);
        for (size_t i = 0; i < array_length(f.diag.entries); i++) fprintf(stderr, "%s\n", ((DiagEntry *)array_get(f.diag.entries, i))->message);
        abort();
    }
    frontend_free(&f);
}
int main(void) {
    rejects("Shared<int> fake = {}", "only be created");
    rejects("type Fake extends Shared<int> = {}", "cannot inherit");
    rejects("type Fake<T> extends Shared<T> = {}\nFake<int> fake = {}", "cannot inherit");
    rejects("__shared_new(0)", "private to");
    rejects("run := () { make := Shared<int>::new; value := make(0) }", "direct checked constructor");
    rejects("run := () { values := [1]; alias := values; shared := Shared<int[]>(move values) }", "live scoped alias");
    rejects("run := () { values := [1]; item := ref values[0]; shared := Shared<int[]>(move values) }", "live scoped alias");
    rejects("Box := type { ref<int> item = null }\nrun := () { Box box = {}; shared := Shared<Box>(move box) }", "borrowed references");
    rejects("view := (ref<int[]> values) -> ref<int> { return values[0] }\nrun := () { values := [1]; shared := Shared<int[]>(move values); item := shared.with_lock(view) }", "protected aliases cannot escape");
    rejects("Holder := type { ref<int> item = null }\nview := (ref<int[]> values) -> Holder { Holder h = { item = values[0] }; return move h }\nrun := () { values := [1]; shared := Shared<int[]>(move values); item := shared.with_lock(view) }", "protected aliases cannot escape");
    rejects("ref<int> outside = null\ninspect := (ref<int> value) -> int { return $outside + value }\nrun := () { shared := Shared<int>(0); shared.with_lock(inspect) }", "unrelated references");
    rejects("resize := (ref<int[]> values) { values.push(42) }\nrun := () { values := [1]; shared := Shared<int[]>(move values); shared.with_lock(resize) }", "verified scoped callback");
    rejects("ref<int> saved = null\nkeep := (ref<int[]> values) { $saved = values[0] }\nrun := () { values := [1]; shared := Shared<int[]>(move values); shared.with_lock(keep) }", "verified scoped callback");
    rejects("read := (ref<int> value) -> int { return value }\nlock_again := (ref<int> value) -> int { inner := Shared<int>(0); return inner.with_lock(read) }\nrun := () { shared := Shared<int>(0); shared.with_lock(lock_again) }", "verified scoped callback");
    rejects("run := () { shared := Shared<int>(0); values := [1]; shared.with_lock((ref<int> value) -> int { return values[0] + value }) }", "verified scoped callback");
    rejects("run := () { shared := Shared<int>(0); shared.with_lock((int value) -> int { return value }) }", "expected 'ref<int>'");
    rejects("Shared::with_locks()", "needs Shared handles");
    rejects("f := (ref<int> a) {}\nShared::with_locks(42, f)", "must be a Shared<T>");
    rejects("f := (ref<int> a) {}\nrun := () { a := Shared<int>(0); Shared::with_locks(a, a, f) }", "one ref<T> per handle");
    rejects("f := (ref<int> a, ref<float> b) {}\nrun := () { a := Shared<int>(0); Shared::with_locks(a, a, f) }", "matching its handle");
    rejects("f := (ref<int> a) {}\nrun := () { a := Shared<int>(0); Shared<int>::with_locks(a, f) }", "infers its types");
    rejects("f := (ref<int> a, ref<int> b) -> ref<int> { return b }\nrun := () { a := Shared<int>(0); Shared::with_locks(a, a, f) }", "protected aliases cannot escape");
    rejects("Holder := type { ref<int> value = null }\nf := (ref<int> a, ref<int> b) -> Holder { Holder h = { value = b }; return move h }\nrun := () { a := Shared<int>(0); Shared::with_locks(a, a, f) }", "protected aliases cannot escape");
    rejects("ref<int> saved = null\nf := (ref<int> a, ref<int> b) { $saved = b }\nrun := () { a := Shared<int>(0); Shared::with_locks(a, a, f) }", "verified scoped callback");
    rejects("ref<int> outside = null\nhelper := (ref<int> a, ref<int> b) -> int { return a + b + $outside }\nf := (ref<int> a, ref<int> b) -> int { return helper(a, b) }\nrun := () { a := Shared<int>(0); Shared::with_locks(a, a, f) }", "unrelated references");
    puts("Shared boundaries reject aliases, hidden escapes, unrelated references, nested locks and unverified callbacks");
    return 0;
}

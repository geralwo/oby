#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "backend/bytecode.h"
#include "compiler/frontend.h"
#include "bytecode/image.h"
#include "native/native.h"
#include "vm/vm.h"

static void rejects(const char *source, const char *reason) {
    Frontend f;
    frontend_init(&f); f.natives = native_catalog(); diag_set_capture(&f.diag, true);
    bool ok = frontend_run(&f, "cancellation-invalid.oby", strdup(source));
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
    rejects("CancellationSource fake = {}", "only be created");
    rejects("CancellationToken fake = {}", "only be created");
    rejects("type Fake extends CancellationToken = {}", "cannot inherit");
    rejects("type Fake extends CancellationSource = {}", "cannot inherit");
    rejects("__cancellation_source()", "private to");
    rejects("run := () { source := CancellationSource(); token := source.token(); token.cancel() }", "no member");
    rejects("work := (CancellationToken token) {}\nrun := () { source := CancellationSource(); token := source.token(); alias := token; t := Thread::spawn(move token, work) }", "live scoped alias");
    Frontend frontend;
    frontend_init(&frontend); frontend.natives = native_catalog();
    assert(frontend_run(&frontend, "cancellation-runtime.oby", strdup(
        "work := (CancellationToken stop, Atomic<int> ready) -> int { ready.store(1); while not stop.is_cancelled() {}; return 42 }\n"
        "duplicate := (ref<CancellationToken> token) -> CancellationToken { return token.clone() }\n"
        "run := () {\nsource := CancellationSource()\ncontroller := source.clone()\nready := Atomic<int>(0)\n"
        "token := source.token()\ncaptured := token.clone()\ntask := Thread::spawn(move token, ready.clone(), work)\n"
        "while ready.load() == 0 {}\ncontroller.cancel()\nassert(task.join() == 42)\nassert(source.is_cancelled())\n"
        "storage := Shared<CancellationToken>(captured.clone())\ncopy := storage.with_lock(duplicate)\nassert(copy.is_cancelled())\n"
        "capture := source.token()\noperation := () [move capture] -> int { return capture.is_cancelled() }\n"
        "worker := Thread::spawn(move operation)\nassert(worker.join() == 1)\n}\nrun()\n")));
    BytecodeProgram *program = bytecode_generate(&frontend.sema, &frontend.arena);
    assert(program);
    size_t size;
    unsigned char *bytes = image_write(program->functions->buffer, program->functions->length, 0, program->global_size, &size);
    Image image;
    assert(bytes && image_load(bytes, size, &image));
    free(bytes); frontend_free(&frontend); bytecode_program_free(program);
    VM vm;
    vm_init(&vm, image.global_size, native_host());
    assert(!vm_run(&vm, image.entry));
    image_free(&image);
    assert(vm_close(&vm));
    puts("cancellation values are opaque, use ordinary worker arguments and retain safe cloned/moved ownership");
    return 0;
}

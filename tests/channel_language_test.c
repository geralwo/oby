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
    bool ok = frontend_run(&f, "channel-invalid.oby", strdup(source));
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
    rejects("Channel<int> fake = {}", "only be created");
    rejects("ChannelSendResult<int> fake = {}", "only be created");
    rejects("ChannelReceiveResult<int> fake = {}", "only be created");
    rejects("type Fake extends Channel<int> = {}", "cannot inherit");
    rejects("__channel_new(1)", "private to");
    rejects("run := () { queue := Channel<int[]>(1); data := [1]; alias := data; queue.send(move data) }", "live scoped alias");
    Frontend frontend;
    frontend_init(&frontend); frontend.natives = native_catalog();
    assert(frontend_run(&frontend, "channel-runtime.oby", strdup(
        "produce := (Channel<int[]> queue) -> int {\n"
        "for (i := 0; i < 20; i += 1) { values := [i]; sent := queue.send(move values); if not sent.ok() { queue.close(); return -1 } }\n"
        "queue.close(); return 20 }\n"
        "consume := (Channel<int[]> queue) -> int { total := 0; done := 0; while not done {\n"
        "item := queue.receive(); if item.closed() { done = 1 } else if item.ok() { values := item.value(); total += values[0] } else { return -1 }\n"
        "}; return total }\n"
        "run := () { queue := Channel<int[]>(1); a := Thread::spawn(queue.clone(), produce); b := Thread::spawn(queue.clone(), consume)\n"
        "assert(a.join() == 20); assert(b.join() == 190)\n"
        "source := CancellationSource(); source.cancel(); data := [42]; failed := queue.send(move data, source.token())\n"
        "assert(failed.cancelled()); recovered := failed.unsent(); assert(recovered[0] == 42)\n"
        "capture := Channel<int>(1); worker := () [move capture] -> int { sent := capture.try_send(7); return capture.receive().value() }\n"
        "task := Thread::spawn(move worker); assert(task.join() == 7)\n"
        "}\nrun()\n")));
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
    puts("channel ownership, workers and results survive frontend disposal and image round trips");
    return 0;
}

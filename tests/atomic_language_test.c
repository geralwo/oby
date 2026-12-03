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
    bool ok = frontend_run(&f, "atomic-invalid.oby", strdup(source));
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
    rejects("Atomic<int> fake = {}", "only be created");
    rejects("type Fake extends Atomic<int> = {}", "cannot inherit");
    rejects("value := Atomic<float>(0.5)", "integer or byte scalar");
    rejects("value := Atomic<String>(\"no\")", "integer or byte scalar");
    rejects("value := Atomic<ref<int>>(null)", "integer or byte scalar");
    rejects("__atomic_new(0)", "private to");
    rejects("work := (Atomic<int> value) {}\nrun := () { value := Atomic<int>(0); alias := value; task := Thread::spawn(move value, work) }", "live scoped alias");
    rejects("run := () { value := Atomic<byte>(0); value.store(256) }", "does not fit");
    Frontend frontend;
    frontend_init(&frontend); frontend.natives = native_catalog();
    assert(frontend_run(&frontend, "atomic-runtime.oby", strdup(
        "work := (Atomic<int> value) -> int { for (i := 0; i < 100; i += 1) { value.fetch_add(1) }; return value.load() }\n"
        "advance := (move Atomic<int> value) -> Atomic<int> { value.fetch_add(1); return move value }\n"
        "read := (ref<Atomic<int>> value) -> int { return value.load() }\n"
        "duplicate := (ref<Atomic<int>> value) -> Atomic<int> { return value.clone() }\n"
        "run := () {\n"
        "value := Atomic<int>(0)\na := Thread::spawn(value.clone(), work)\nb := Thread::spawn(value.clone(), work)\n"
        "a.join()\nb.join()\nassert(value.load() == 200)\n"
        "assert(value.compare_exchange(199, 1000) == 200)\nassert(value.load() == 200)\n"
        "assert(value.compare_exchange(200, 200) == 200)\n"
        "owned := value.clone()\nstorage := Shared<Atomic<int>>(move owned)\ncopy := storage.with_lock(duplicate)\n"
        "assert(copy.fetch_add(1) == 200)\nassert(storage.with_lock(read) == 201)\n"
        "bytes := Atomic<byte>(255)\nassert(bytes.fetch_add(1) == 255)\nassert(bytes.load() == 0)\n"
        "wide := Atomic<uint64>(18446744073709551615)\nassert(wide.fetch_add(1) == 18446744073709551615)\nassert(wide.load() == 0)\n"
        "task := Thread::spawn(value.clone(), advance)\noutcome := task.join_result()\nassert(outcome.ok())\n"
        "result := outcome.value()\nassert(result.load() == 202)\ncaptured := result.clone()\n"
        "worker := () [move captured] -> int { return captured.fetch_sub(1) }\nt := Thread::spawn(move worker)\n"
        "assert(t.join() == 202)\nassert(value.load() == 201)\n}\nrun()\n")));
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
    puts("Atomic opaque integer handles run across workers, captured owners, protected storage, outcomes and retained images");
    return 0;
}

#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "backend/bytecode.h"
#include "compiler/frontend.h"
#include "bytecode/image.h"
#include "core/bytes.h"
#include "native/native.h"
#include "vm/vm.h"

static Function *find(Function *const *functions, size_t count, const char *name) {
    for (size_t i = 0; i < count; i++)
        if (functions[i]->name && !strcmp(functions[i]->name, name)) return functions[i];
    abort();
}
/* Format 29: locate the contract block independently of the loader, so malformed
   records exercise reader validation rather than only writer refusals. */
static size_t contract_at(Function *const *functions, size_t index) {
    size_t off = 36;
    for (size_t i = 0; i <= index; i++) {
        Function *f = functions[i];
        off += 4 + strlen(f->name) + 4 + f->code_len * 8 + 4;
        for (size_t j = 0; j < f->const_count; j++) {
            Const c = f->consts[j];
            off += c.kind == CONST_FUNC ? 5 : c.kind == CONST_STRING ? 5 + c.as.str->length : 9;
        }
        off += 32 + f->up_count * 8 + 8 + f->cleanup_count * 24;
        if (i == index) return off;
        off += 28;
        if (f->concurrency.checked) off += (size_t)f->param_count * 44 + f->up_count * 12 + f->concurrency.global_count * 8;
    }
    abort();
}
static void refuses(VM *vm, Function *entry, Function *fn, const char *reason) {
    VMError error;
    assert(vm_prepare_worker(vm, entry, fn, &error));
    assert(strstr(error.message, reason));
    assert(!vm->program && !vm->worker && !vm->storage && !vm->root_ran);
}
typedef struct { VM *vm; pthread_barrier_t *barrier; int input; } Work;
static void *run(void *context) {
    Work *work = context;
    pthread_barrier_wait(work->barrier);
    unsigned char args[5];
    args[0] = 2;
    memcpy(args + 1, &work->input, sizeof work->input);
    for (int i = 0; i < 50; i++) {
        int32_t result = -1;
        VMError error;
        assert(!vm_call_worker(work->vm, args, sizeof args, &result, sizeof result, &error));
        assert(result == work->input * 2 + 2 && !work->vm->frame_count);
    }
    return NULL;
}
int main(void) {
    Frontend frontend;
    frontend_init(&frontend); frontend.natives = native_catalog();
    assert(frontend_run(&frontend, "workers.oby", strdup(
        "stamp := 0\nprint(\"top-level must not execute\\n\")\n"
        "helper := (int n) -> int { return n * 2 }\nalias := helper\n"
        "worker := (byte prefix, int n) -> int { return $alias(n) + int(prefix) }\n"
        "count := (int n) -> int { if n <= 0 { return 0 }; return count(n - 1) + 1 }\n"
        "bad := () -> int { return $stamp }\n"
        "native := () { print(\"unsafe\") }\n"
        "heap := (int[] values) -> int { return values.length }\n"
        "result := () -> int[] { return [1] }\n"
        "make := (int n) -> () -> int { return () -> int { return n } }\n"
        "make_owned := (move int[] data) -> () -> int { return () [move data] -> int { return data.length } }\n")));
    BytecodeProgram *program = bytecode_generate(&frontend.sema, &frontend.arena);
    assert(program);
    Function **functions = program->functions->buffer;
    size_t count = program->functions->length;
    Function *worker = find(functions, count, "worker");
    assert(worker->concurrency.checked && !worker->concurrency.effects);
    assert(worker->concurrency.parameters[0].offset == 0 && worker->concurrency.parameters[0].size == 1);
    assert(worker->concurrency.parameters[1].offset == 1 && worker->concurrency.parameters[1].size == 4);
    assert(worker->concurrency.global_count >= 1);
    Function *heap = find(functions, count, "heap");
    assert(heap->concurrency.parameters[0].transfer == CONCURRENCY_TRANSFER_OWNED);
    assert(heap->concurrency.parameters[0].loans == CONCURRENCY_PARAMETER_READ);
    size_t size;
    unsigned char *bytes = image_write(functions, count, 0, program->global_size, &size);
    assert(bytes);
    size_t worker_index = 0;
    while (functions[worker_index] != worker) worker_index++;
    size_t off = contract_at(functions, worker_index);
    const size_t corrupt[] = {off, off + 4, off + 16, off + 24, off + 28, off + 28 + 8, off + 28 + 12, off + 28 + 16,
        off + 28 + 88, off + 28 + 88 + 4, off + 28 + 20,
        off + 28 + 24, off + 28 + 28, off + 28 + 32, off + 28 + 36, off + 28 + 40};
    for (size_t i = 0; i < sizeof corrupt / sizeof *corrupt; i++) {
        unsigned char *copy = malloc(size);
        memcpy(copy, bytes, size); put_u32(copy + corrupt[i],
            corrupt[i] == off + 28 + 20 || corrupt[i] == off + 28 + 36 ? UINT32_MAX - 1 : UINT32_MAX);
        Image invalid;
        assert(!image_load(copy, size, &invalid));
        free(copy);
    }
    unsigned char saved = bytes[8]; bytes[8] = 23;
    Image old;
    assert(!image_load(bytes, size, &old)); bytes[8] = saved;
    Image image;
    assert(image_load(bytes, size, &image));
    free(bytes);
    frontend_free(&frontend);
    bytecode_program_free(program);
    worker = find(image.functions, image.count, "worker");
    VM vm;
    vm_init(&vm, image.global_size, NULL);
    FunctionConcurrency contract = worker->concurrency;
    memset(&worker->concurrency, 0, sizeof worker->concurrency);
    refuses(&vm, image.entry, worker, "invalid concurrency metadata");
    worker->concurrency = contract;
    Function *foreign = function_new("foreign");
    Function *dependency = worker->concurrency.globals[0].function;
    worker->concurrency.globals[0].function = foreign;
    refuses(&vm, image.entry, worker, "immutable function code");
    worker->concurrency.globals[0].function = dependency;
    function_free(foreign); ob_free((Obj *)foreign);
    refuses(&vm, image.entry, image.entry, "matching artifact");
    refuses(&vm, image.entry, find(image.functions, image.count, "bad"), "unverified");
    refuses(&vm, image.entry, find(image.functions, image.count, "native"), "unverified");
    refuses(&vm, image.entry, find(image.functions, image.count, "heap"), "inputs");
    refuses(&vm, image.entry, find(image.functions, image.count, "result"), "captures/results");
    Function *captured = NULL, *owned_capture = NULL;
    for (size_t i = 0; i < image.count; i++) if (image.functions[i]->up_count) {
        if (image.functions[i]->concurrency.captures[0].moves) owned_capture = image.functions[i];
        else captured = image.functions[i];
    }
    assert(captured && captured->concurrency.captures[0].transfer == 0);
    assert(owned_capture && owned_capture->concurrency.captures[0].transfer == CONCURRENCY_TRANSFER_OWNED);
    Function *make_owned = find(image.functions, image.count, "make_owned");
    assert(make_owned->concurrency.parameters[0].moves &&
        (make_owned->concurrency.parameters[0].loans & CONCURRENCY_PARAMETER_CONSUME));
    refuses(&vm, image.entry, captured, "captures/results");
    /* A forged pure mask cannot hide a global access absent from dependencies. */
    Function *bad = find(image.functions, image.count, "bad");
    uint32_t effects = bad->concurrency.effects, body = bad->concurrency.body_effects;
    bad->concurrency.effects = bad->concurrency.body_effects = 0;
    refuses(&vm, image.entry, bad, "undeclared global");
    bad->concurrency.effects = effects; bad->concurrency.body_effects = body;
    Function *native = find(image.functions, image.count, "native");
    effects = native->concurrency.effects; body = native->concurrency.body_effects;
    native->concurrency.effects = native->concurrency.body_effects = 0;
    refuses(&vm, image.entry, native, "unverified"); /* native reachability survives zero behavior review */
    native->concurrency.calls_native = false;
    refuses(&vm, image.entry, native, "native runtime contracts"); /* instruction guard */
    native->concurrency.calls_native = true;
    native->concurrency.effects = effects; native->concurrency.body_effects = body;
    VMError error;
    Function *recursive = find(image.functions, image.count, "count");
    assert(!vm_prepare_worker(&vm, image.entry, recursive, &error));
    int32_t input = 8, output = -1;
    assert(!vm_call_worker(&vm, &input, sizeof input, &output, sizeof output, &error) && output == input);
    assert(vm_close(&vm));
    VM first, second;
    vm_init(&first, image.global_size, NULL); vm_init(&second, image.global_size, NULL);
    assert(!vm_prepare_worker(&first, image.entry, worker, &error));
    assert(!vm_prepare_worker(&second, image.entry, worker, &error));
    assert(vm_prepare(&first, image.entry, &error));
    assert(vm_run(&first, image.entry));
    assert(vm_call(&first, (Obj *)worker, NULL, 0, &output, sizeof output, &error));
    assert(vm_prepare_worker(&first, image.entry, worker, &error));
    assert(vm_call_worker(&first, &input, sizeof input, &output, sizeof output, &error));
    assert(output == input && !first.root_ran);
    image_free(&image); /* Both VMs retain code, contracts, dependencies and constants. */
    pthread_barrier_t barrier;
    assert(!pthread_barrier_init(&barrier, NULL, 2));
    Work a = {&first, &barrier, 20}, b = {&second, &barrier, 70};
    pthread_t left, right;
    assert(!pthread_create(&left, NULL, run, &a)); assert(!pthread_create(&right, NULL, run, &b));
    pthread_join(left, NULL); pthread_join(right, NULL);
    assert(!first.root_ran && !second.root_ran);
    assert(vm_close(&first) && vm_close(&second));
    pthread_barrier_destroy(&barrier);
    puts("worker contracts survive images/frontend disposal; isolated VMs seed immutable dependencies without running top-level code");
    return 0;
}

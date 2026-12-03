#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "backend/bytecode.h"
#include "bytecode/image.h"
#include "compiler/frontend.h"
#include "core/context.h"
#include "native/native.h"
#include "vm/vm.h"

typedef struct {
    VM *vm;
    unsigned calls, caught;
    char error[512];
    VMError callback_error;
} TestHost;
typedef struct { Obj *callback; int32_t value; } BridgeArgs;

static const char *bridge(const NativeBinding *binding, void *input, void *output) {
    TestHost *host = binding->context;
    BridgeArgs arguments, after;
    memcpy(&arguments, input, sizeof arguments);
    host->calls++;
    int saved_frames = host->vm->frame_count;
    RuntimeContext *caller = runtime_context_current();
    Array *scratch = NULL;
    native_call(native_find("str_buf_scratch"), NULL, &scratch);
    assert(scratch);
    for (const char *p = "parent"; *p; p++) assert(array_push(scratch, p) == 0);
    native_error("parent error sentinel");
    Arena arena;
    arena_init(&arena);
    Arena *previous_arena = ob_arena();
    ob_set_arena(&arena);
    int32_t returned = -123;
    VMError error;
    int status = vm_call(host->vm, arguments.callback, &arguments.value, sizeof arguments.value,
                         &returned, sizeof returned, &error);
    assert(runtime_context_current() == caller && ob_arena() == &arena);
    assert(host->vm->frame_count == saved_frames);
    assert(!strcmp(native_last_error(), "parent error sentinel"));
    assert(scratch->length == 6 && !memcmp(scratch->buffer, "parent", 6));
    memcpy(&after, input, sizeof after);
    assert(after.callback == arguments.callback && after.value == arguments.value);
    ob_set_arena(previous_arena);
    arena_free(&arena);
    native_error(NULL);
    if (binding->function) { /* the catch variant deliberately handles failure */
        assert(status && returned == -123 && error.message[0] && error.trace[0]);
        host->caught++;
        host->callback_error = error;
        returned = 123;
    } else if (status) {
        snprintf(host->error, sizeof host->error, "%s", error.message);
        return host->error;
    }
    memcpy(output, &returned, sizeof returned);
    return NULL;
}

static void unused(void *arguments, void *result) { (void)arguments; (void)result; }
static NativeBinding resolve(void *context, const NativeDecl *declaration) {
    if (!strcmp(declaration->name, "context_bridge")) return (NativeBinding){context, NULL, bridge};
    if (!strcmp(declaration->name, "context_catch")) return (NativeBinding){context, unused, bridge};
    const NativeHost *standard = native_host();
    return standard->resolve(standard->context, declaration);
}

static Function *find_function(Function *const *functions, size_t count, const char *name) {
    for (size_t i = 0; i < count; i++)
        if (functions[i]->name && !strcmp(functions[i]->name, name)) return functions[i];
    return NULL;
}

static void exercise(VM *vm, Function *entry, Function *answer, Function *owned, Function *wide_result, Function *take, TestHost *host) {
    assert(vm_run(vm, entry) == 0 && vm->frame_count == 0 && host->calls > 10 && host->caught == 2);
    int32_t value = 40, result = 0;
    VMError error;
    assert(vm_call(vm, (Obj *)answer, &value, sizeof value, &result, sizeof result, &error) == 0);
    assert(result == 42 && !error.message[0] && vm->frame_count == 0);
    /* A rejected call neither writes a result nor transfers input ownership. */
    result = 777;
    assert(vm_call(vm, (Obj *)answer, NULL, 0, &result, sizeof result, &error));
    assert(strstr(error.message, "argument size") && result == 777);
    assert(vm_call(vm, (Obj *)answer, &value, sizeof value, &result, 1, &error));
    assert(strstr(error.message, "too small") && result == 777);
    assert(vm_call(vm, NULL, NULL, 0, NULL, 0, &error));
    assert(vm_call(vm, (Obj *)entry, NULL, 0, NULL, 0, &error));
    String *input = string_new("transferred");
    assert(input);
    assert(vm_call(vm, (Obj *)take, &input, sizeof input, &result, 1, &error));
    assert(!strcmp(string_data(input), "transferred"));
    /* Accepted entry consumes move parameters even when the body fails. Leak
       and address sanitizers verify cleanup; the host must not destroy input. */
    assert(vm_call(vm, (Obj *)take, &input, sizeof input, &result, sizeof result, &error));
    assert(strstr(error.message, "consumed") && result == 777 && vm->frame_count == 0);
    int32_t *wide = calloc(5000, sizeof *wide);
    assert(wide && wide_result->result_bytes == 5000 * sizeof *wide);
    assert(vm_call(vm, (Obj *)wide_result, &value, sizeof value, wide, 5000 * sizeof *wide, &error) == 0);
    assert(wide[4999] == value && wide[0] == 0);
    free(wide);
    /* Retained code/imports/schema still work after wrapper/frontend disposal. */
    Arena ambient;
    arena_init(&ambient);
    Arena *previous = ob_arena();
    ob_set_arena(&ambient);
    String *text = NULL;
    assert(vm_call(vm, (Obj *)owned, NULL, 0, &text, sizeof text, &error) == 0);
    assert(text && !strcmp(string_data(text), "owned 42") && !(text->base.flags & OBJ_F_ARENA));
    assert(ob_arena() == &ambient);
    ob_destroy(vm->schema, owned->result_drop, (Obj *)text);
    ob_set_arena(previous);
    arena_free(&ambient);
    VMError preserved = host->callback_error;
    assert(vm_close(vm));
    assert(strstr(preserved.message, "callback") && preserved.trace[0]);
    assert(vm_close(vm)); /* cleanup is idempotent */
}

int main(void) {
    assert(native_add_borrowing("context_bridge", unused, "((int) -> int, int) -> int", false));
    assert(native_add_borrowing("context_catch", unused, "((int) -> int, int) -> int", false));
    const char *script =
        "bridge := extern context_bridge((int) -> int callback, int value) -> int\n"
        "catch := extern context_catch((int) -> int callback, int value) -> int\n"
        "Wide := struct int[5000]\n"
        "answer := (int value) -> int { return value + 2 }\n"
        "owned := () -> String { return \"owned ${42}\" }\n"
        "take := (move String text) -> int { assert(text.length > 0); panic(\"consumed\"); return 0 }\n"
        "recurse := (int n) -> int { if n <= 0 { return 0 }; return bridge(recurse, n - 1) + 1 }\n"
        "wide := (int n) -> int { values := Wide(); values[4999] = n; return values[4999] + 2 }\n"
        "wide_result := (int n) -> Wide { values := Wide(); values[4999] = n; return values }\n"
        "divide := (int n) -> int { text := \"cleanup ${n}\"; return n / (n - n) }\n"
        "bad := (int n) -> int { text := \"cleanup ${n}\"; panic(\"callback failure\"); return 0 }\n"
        "run := () {\n"
        "    offset := 2\n"
        "    callback := (int n) -> int { text := \"nested ${n}\"; return n + offset }\n"
        "    assert(bridge(callback, 40) == 42)\n"
        "}\n"
        "run()\n"
        "assert(bridge(recurse, 12) == 12)\n"
        "assert(bridge(wide, 40) == 42)\n"
        "assert(catch(divide, 4) == 123)\n"
        "assert(catch(bad, 4) == 123)\n"
        "assert(bridge(answer, 40) == 42)\n";
    char *source = malloc(strlen(script) + 1);
    assert(source);
    strcpy(source, script);
    Frontend frontend;
    frontend_init(&frontend);
    frontend.natives = native_catalog();
    assert(frontend_run(&frontend, "callbacks.oby", source));
    BytecodeProgram *program = bytecode_generate(&frontend.sema, &frontend.arena);
    assert(program);
    frontend_free(&frontend);
    Function *entry = program->main;
    Function *answer = find_function(program->functions->buffer, program->functions->length, "answer");
    Function *owned = find_function(program->functions->buffer, program->functions->length, "owned");
    Function *wide_result = find_function(program->functions->buffer, program->functions->length, "wide_result");
    Function *take = find_function(program->functions->buffer, program->functions->length, "take");
    assert(answer && answer->result_bytes == 4 && owned && owned->result_drop != DROP_NONE);
    size_t size;
    unsigned char *bytes = image_write(program->functions->buffer, program->functions->length, 0,
                                       program->global_size, &size);
    assert(bytes);
    VM vm;
    TestHost host = {.vm = &vm};
    NativeHost natives = {&host, resolve};
    vm_init(&vm, program->global_size, &natives);
    VMError error;
    assert(vm_prepare(&vm, entry, &error) == 0);
    bytecode_program_free(program);
    exercise(&vm, entry, answer, owned, wide_result, take, &host);

    Image image;
    assert(image_load(bytes, size, &image));
    free(bytes);
    host = (TestHost){.vm = &vm};
    vm_init(&vm, image.global_size, &natives);
    entry = image.entry;
    answer = find_function(image.functions, image.count, "answer");
    owned = find_function(image.functions, image.count, "owned");
    wide_result = find_function(image.functions, image.count, "wide_result");
    take = find_function(image.functions, image.count, "take");
    assert(vm_prepare(&vm, entry, &error) == 0);
    image_free(&image);
    exercise(&vm, entry, answer, owned, wide_result, take, &host);
    puts("VM callbacks preserve frames, native buffers, scratch/errors, arenas, closures and artifact lifetime");
    return 0;
}

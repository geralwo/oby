#include <assert.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "compiler/type.h"
#include "native/call.h"

void *__real_malloc(size_t size);
static bool counting;
static size_t calls, fail_at = SIZE_MAX;
void *__wrap_malloc(size_t size) { return counting && calls++ == fail_at ? NULL : __real_malloc(size); }
typedef struct { const void *borrow; bool rejected; } ThreadCheck;
static void *wrong_thread(void *input) {
    ThreadCheck *check = input; size_t length; char error[512];
    char *value = native_c_va_format("%d", check->borrow, &length, error, sizeof error);
    check->rejected = !value && strstr(error, "not active"); free(value); return NULL;
}
typedef struct { const char *expected; const void *last_borrow; bool check_thread; } Context;
static bool format_entry(void *input, const void *arguments, void *result, char *error, size_t capacity) {
    Context *context = input; const char *format; const void *borrow;
    memcpy(&format, arguments, sizeof format);
    memcpy(&borrow, (const unsigned char *)arguments + sizeof format, sizeof borrow);
    context->last_borrow = borrow;
    if (context->check_thread) {
        ThreadCheck check = {borrow, false}; pthread_t thread;
        assert(!pthread_create(&thread, NULL, wrong_thread, &check));
        assert(!pthread_join(thread, NULL) && check.rejected);
    }
    size_t length; char *first = native_c_va_format(format, borrow, &length, error, capacity);
    if (!first) return false;
    assert(length == strlen(context->expected) && !strcmp(first, context->expected)); free(first);
    char *second = native_c_va_format(format, borrow, &length, error, capacity);
    if (!second) return false;
    assert(!strcmp(second, context->expected)); free(second);
    int32_t count = (int32_t)length; memcpy(result, &count, sizeof count); return true;
}
typedef int (*Formatter)(const char *, va_list);
static int emit(Formatter formatter, bool failure, const char *expected, const char *format, ...) {
    va_list args; va_start(args, format);
    NativeCErrorScope scope; native_c_error_begin(&scope);
    int result = formatter(format, args);
    const char *error = native_c_error_end(&scope);
    if (failure) assert(error && strstr(error, "out of memory") && result == 0);
    else assert(!error && result == (int)strlen(expected));
    char unchanged[256]; assert(vsnprintf(unchanged, sizeof unchanged, format, args) == (int)strlen(expected));
    assert(!strcmp(unchanged, expected)); va_end(args); return result;
}
int main(void) {
    assert(native_c_va_supported());
    Arena arena; arena_init(&arena); TypeContext types; type_context_init(&types, &arena);
    Type *parameters[] = {type_reference(&types, types.byte), types.c_va_list};
    Type *signature = type_func(&types, parameters, 2, types.int_type);
    const char *json = type_c_signature_json(&arena, signature); char error[512];
    NativeCSignature *prepared = native_c_signature_read(json, error, sizeof error); assert(prepared);
    Context context = {"42 1.25 hello", NULL, true};
    NativeCClosure *closure = native_c_closure_new(prepared, format_entry, &context, error, sizeof error); assert(closure);
    Formatter formatter; void (*pointer)(void) = native_c_closure_pointer(closure);
    _Static_assert(sizeof formatter == sizeof pointer, "target C function pointer representation");
    memcpy(&formatter, &pointer, sizeof formatter);
    emit(formatter, false, context.expected, "%d %.2f %s", 42, 1.25, "hello");
    context.check_thread = false;
    size_t length; assert(!native_c_va_format("%d", context.last_borrow, &length, error, sizeof error));
    assert(strstr(error, "not active"));
    counting = true; calls = 0;
    emit(formatter, false, context.expected, "%d %.2f %s", 42, 1.25, "hello");
    counting = false; size_t total = calls; assert(total == 2);
    for (size_t i = 0; i < total; i++) {
        calls = 0; fail_at = i; counting = true;
        emit(formatter, true, context.expected, "%d %.2f %s", 42, 1.25, "hello");
        counting = false; fail_at = SIZE_MAX;
        assert(!native_c_va_format("%d", context.last_borrow, &length, error, sizeof error));
    }
    emit(formatter, false, context.expected, "%d %.2f %s", 42, 1.25, "hello");
    native_c_closure_free(closure); native_c_signature_free(prepared); arena_free(&arena);
    puts("va_list borrows expire at callback return, reject other threads and unwind formatting allocation failures");
    return 0;
}

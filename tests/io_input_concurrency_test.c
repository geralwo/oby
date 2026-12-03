#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#include "backend/bytecode.h"
#include "compiler/frontend.h"
#include "core/string.h"
#include "native/native.h"
#include "vm/vm.h"

static int line_id, char_id, all_id, close_id, seek_id, tell_id;

static int32_t character(int fd) {
    int32_t value = fd;
    native_call(char_id, &value, &value); /* in-place native arguments/results */
    return value;
}
static String *line(int fd) {
    int32_t input = fd;
    String *result = NULL;
    native_call(line_id, &input, &result);
    return result;
}
static String *all(int fd) {
    int32_t input = fd;
    String *result = NULL;
    native_call(all_id, &input, &result);
    return result;
}
static void close_native(int fd) {
    int32_t value = fd;
    native_call(close_id, &value, &value);
    assert(value == 0);
}
static int64_t seek_native(int fd, int64_t offset, int whence) {
    struct { int32_t fd; int64_t offset; int32_t whence; } input = {fd, offset, whence};
    int64_t result;
    native_call(seek_id, &input, &result);
    return result;
}
static int64_t tell_native(int fd) {
    int32_t input = fd;
    int64_t result;
    native_call(tell_id, &input, &result);
    return result;
}
static int temporary(const char *text) {
    char path[] = "/tmp/oby-input-XXXXXX";
    int fd = mkstemp(path);
    assert(fd >= 0 && unlink(path) == 0);
    size_t size = strlen(text);
    assert(write(fd, text, size) == (ssize_t)size && lseek(fd, 0, SEEK_SET) == 0);
    return fd;
}
static void expect(String *text, const char *expected) {
    assert(text && text->length == strlen(expected));
    assert(!memcmp(string_data(text), expected, text->length));
    string_free(text);
}

enum { WORKERS = 8, LINES = 1200 };
static pthread_barrier_t start;
static unsigned seen[LINES];
static pthread_mutex_t seen_mutex = PTHREAD_MUTEX_INITIALIZER;
static void *read_lines(void *argument) {
    int fd = *(int *)argument;
    pthread_barrier_wait(&start);
    for (;;) {
        String *text = line(fd);
        if (!text) break;
        unsigned value = LINES;
        assert(sscanf(string_data(text), "record %u", &value) == 1 && value < LINES);
        char expected[32];
        snprintf(expected, sizeof expected, "record %04u\n", value);
        assert(!strcmp(string_data(text), expected));
        string_free(text);
        pthread_mutex_lock(&seen_mutex);
        seen[value]++;
        pthread_mutex_unlock(&seen_mutex);
    }
    return NULL;
}
static void concurrent_lines(void) {
    int fd = temporary("");
    for (unsigned i = 0; i < LINES; i++) {
        char text[32];
        int size = snprintf(text, sizeof text, "record %04u\n", i);
        assert(write(fd, text, (size_t)size) == size);
    }
    assert(lseek(fd, 0, SEEK_SET) == 0);
    assert(pthread_barrier_init(&start, NULL, WORKERS) == 0);
    pthread_t workers[WORKERS];
    for (unsigned i = 0; i < WORKERS; i++) assert(!pthread_create(&workers[i], NULL, read_lines, &fd));
    for (unsigned i = 0; i < WORKERS; i++) assert(!pthread_join(workers[i], NULL));
    pthread_barrier_destroy(&start);
    for (unsigned i = 0; i < LINES; i++) assert(seen[i] == 1);
    assert(tell_native(fd) == (int64_t)strlen("record 0000\n") * LINES);
    close_native(fd);
}

typedef struct {
    VM *vm;
    Function *function;
    int32_t fd;
    String *result;
} VMRead;
static void *vm_read(void *argument) {
    VMRead *read = argument;
    VMError error;
    assert(vm_call(read->vm, (Obj *)read->function, &read->fd, sizeof read->fd,
                   &read->result, sizeof read->result, &error) == 0);
    return NULL;
}
static void vm_migration(void) {
    char *source = strdup("next := (int fd) -> String { return io::read_line(fd) }\n");
    assert(source);
    Frontend frontend;
    frontend_init(&frontend);
    frontend.natives = native_catalog();
    assert(frontend_run(&frontend, "input-migration.oby", source));
    BytecodeProgram *program = bytecode_generate(&frontend.sema, &frontend.arena);
    assert(program);
    frontend_free(&frontend);
    Function *next = NULL;
    for (size_t i = 0; i < program->functions->length; i++) {
        Function *fn = *(Function **)array_get(program->functions, i);
        if (fn->name && !strcmp(fn->name, "next")) next = fn;
    }
    assert(next);
    int fd = temporary("first\nsecond\nthird\nfourth\n");
    VM vm;
    vm_init(&vm, program->global_size, native_host());
    VMError error;
    assert(vm_prepare(&vm, program->main, &error) == 0);
    VMRead read = {&vm, next, fd, NULL};
    pthread_t worker;
    assert(!pthread_create(&worker, NULL, vm_read, &read) && !pthread_join(worker, NULL));
    expect(read.result, "first\n");
    assert(tell_native(fd) == 6);
    /* A new OS thread, then the main thread, enter the same idle VM. */
    assert(!pthread_create(&worker, NULL, vm_read, &read) && !pthread_join(worker, NULL));
    expect(read.result, "second\n");
    vm_read(&read);
    expect(read.result, "third\n");
    assert(vm_close(&vm));
    bytecode_program_free(program);
    /* Closing the originating VM must not discard the descriptor's read-ahead. */
    expect(all(fd), "fourth\n");
    close_native(fd);
}

typedef struct {
    int fd;
    pthread_mutex_t mutex;
    pthread_cond_t condition;
    bool done;
    bool write;
} BlockedRead;
static void *blocked_line(void *argument) {
    BlockedRead *state = argument;
    expect(line(state->fd), "x\n");
    return NULL;
}
static void *independent_read(void *argument) {
    BlockedRead *state = argument;
    if (state->write) {
        char text[] = "request";
        Array bytes;
        array_init(&bytes, 1);
        bytes.buffer = text; bytes.capacity = sizeof text - 1;
        array_set_length(&bytes, sizeof text - 1);
        struct { int32_t fd; Array *bytes; int32_t count; } input = {state->fd, &bytes, sizeof text - 1};
        int32_t result;
        native_call(native_find("write"), &input, &result);
        assert(result == sizeof text - 1);
    } else {
        expect(line(state->fd), "independent\n");
    }
    pthread_mutex_lock(&state->mutex);
    state->done = true;
    pthread_cond_signal(&state->condition);
    pthread_mutex_unlock(&state->mutex);
    return NULL;
}
static void independent_descriptors(bool duplex) {
    int pipefd[2];
    assert((duplex ? socketpair(AF_UNIX, SOCK_STREAM, 0, pipefd) : pipe(pipefd)) == 0);
    assert(write(pipefd[1], "x", 1) == 1);
    BlockedRead blocked = {.fd = pipefd[0]};
    pthread_t blocker;
    assert(!pthread_create(&blocker, NULL, blocked_line, &blocked));
    /* Observe that the reader consumed the prefix and owns its descriptor
       while waiting for the newline, before starting the unrelated read. */
    struct timespec deadline;
    assert(clock_gettime(CLOCK_MONOTONIC, &deadline) == 0);
    deadline.tv_sec += 5;
    int available = 1;
    while (available) {
        assert(ioctl(pipefd[0], FIONREAD, &available) == 0);
        struct timespec now;
        assert(clock_gettime(CLOCK_MONOTONIC, &now) == 0 && now.tv_sec < deadline.tv_sec);
        sched_yield();
    }
    BlockedRead other = {.fd = duplex ? pipefd[0] : temporary("independent\n"), .write = duplex,
        .mutex = PTHREAD_MUTEX_INITIALIZER, .condition = PTHREAD_COND_INITIALIZER};
    pthread_t worker;
    assert(!pthread_create(&worker, NULL, independent_read, &other));
    assert(clock_gettime(CLOCK_REALTIME, &deadline) == 0);
    deadline.tv_sec += 5;
    pthread_mutex_lock(&other.mutex);
    int status = 0;
    while (!other.done && !status) status = pthread_cond_timedwait(&other.condition, &other.mutex, &deadline);
    bool progressed = other.done;
    pthread_mutex_unlock(&other.mutex);
    /* Always release the blocked reader, so a failed assertion won't leave
       another thread stuck merely because the implementation serialized all fds. */
    assert(write(pipefd[1], "\n", 1) == 1);
    assert(!pthread_join(blocker, NULL) && !pthread_join(worker, NULL));
    assert(progressed);
    pthread_mutex_destroy(&other.mutex);
    pthread_cond_destroy(&other.condition);
    if (duplex) {
        char request[7];
        assert(read(pipefd[1], request, sizeof request) == sizeof request && !memcmp(request, "request", sizeof request));
    } else close_native(other.fd);
    close_native(pipefd[0]);
    close_native(pipefd[1]);
}

static void mixed_reads_and_reuse(void) {
    int fd = temporary("a0123456789tail");
    assert(character(fd) == 'a' && tell_native(fd) == 1);
    const char *names[] = {"read", "io_read_full", "io_read_string", "io_read_bytes"};
    for (size_t i = 0; i < sizeof names / sizeof *names; i++) {
        if (i < 2) {
            char bytes[2] = {0};
            Array array;
            array_init(&array, 1);
            array.buffer = bytes; array.capacity = sizeof bytes;
            array_set_length(&array, sizeof bytes);
            struct { int32_t fd; Array *bytes; int32_t count; } input = {fd, &array, 2};
            int32_t result;
            native_call(native_find(names[i]), &input, &result);
            assert(result == 2 && !memcmp(bytes, "0123" + i * 2, 2));
        } else {
            struct { int32_t fd, count; } input = {fd, 3};
            if (i == 2) {
                String *text;
                native_call(native_find(names[i]), &input, &text);
                expect(text, "456");
            } else {
                Array *bytes;
                native_call(native_find(names[i]), &input, &bytes);
                assert(bytes && bytes->length == 3 && !memcmp(bytes->buffer, "789", 3));
                array_destroy(bytes);
            }
        }
    }
    assert(tell_native(fd) == 11 && seek_native(fd, -2, SEEK_CUR) == 9);
    expect(all(fd), "89tail");
    assert(seek_native(fd, 0, SEEK_SET) == 0 && character(fd) == 'a');
    close_native(fd); /* unread bytes must not leak into a reused descriptor */
    int replacement = temporary("fresh\n");
    if (replacement != fd) {
        assert(dup2(replacement, fd) == fd);
        close_native(replacement);
    }
    expect(line(fd), "fresh\n");
    close_native(fd);

    int pipes[2];
    assert(!pipe(pipes) && write(pipes[1], "abc\n", 4) == 4);
    close_native(pipes[1]);
    assert(character(pipes[0]) == 'a');
    assert(seek_native(pipes[0], 0, SEEK_CUR) == -1);
    expect(all(pipes[0]), "bc\n"); /* failed seek must preserve unread bytes */
    close_native(pipes[0]);

    int many[40];
    for (size_t i = 0; i < sizeof many / sizeof *many; i++) {
        many[i] = temporary("ab");
        assert(character(many[i]) == 'a');
    }
    for (size_t i = sizeof many / sizeof *many; i > 0; i--) {
        assert(character(many[i - 1]) == 'b');
        close_native(many[i - 1]);
    }
    assert(character(-1) == -1);
    int32_t error;
    native_call(native_find("io_last_error"), NULL, &error);
    assert(error == EBADF);
}

int main(void) {
    native_register_std();
    line_id = native_find("io_read_line"); char_id = native_find("io_read_char");
    all_id = native_find("io_read_all"); close_id = native_find("io_close");
    seek_id = native_find("io_seek"); tell_id = native_find("io_tell");
    concurrent_lines();
    vm_migration();
    independent_descriptors(false);
    independent_descriptors(true);
    mixed_reads_and_reuse();
    puts("descriptor input survives VM/thread migration; concurrent reads, offsets, reuse and independent progress are synchronized");
    return 0;
}

#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include "core/array.h"
#include "native/native.h"

void *__real_calloc(size_t count, size_t size);
static bool refuse;
void *__wrap_calloc(size_t count, size_t size) {
    if (refuse) { refuse = false; errno = ENOMEM; return NULL; }
    return __real_calloc(count, size);
}
int main(void) {
    native_register_std();
    char path[] = "/tmp/oby-input-oom-XXXXXX";
    int32_t fd = mkstemp(path);
    assert(fd >= 0 && unlink(path) == 0 && write(fd, "abc\n", 4) == 4);
    char bytes[8] = {0};
    Array buffer;
    array_init(&buffer, 1);
    buffer.buffer = bytes; buffer.capacity = sizeof bytes;
    array_set_length(&buffer, sizeof bytes);
    struct { int32_t fd; Array *bytes; int32_t count; } read_args = {fd, &buffer, 1};
    struct { int32_t fd, count; } count_args = {fd, 1};
    struct { int32_t fd; int64_t offset; int32_t whence; } seek_args = {fd, 0, SEEK_SET};
    const char *names[] = {"read", "io_read_full", "io_read_string", "io_read_bytes",
        "io_read_line", "io_read_char", "io_read_all", "io_close", "io_seek", "io_tell"};
    for (size_t i = 0; i < sizeof names / sizeof *names; i++) {
        assert(lseek(fd, 0, SEEK_SET) == 0);
        void *arguments = i == 0 || i == 1 ? (void *)&read_args :
            i == 2 || i == 3 ? (void *)&count_args : i == 8 ? (void *)&seek_args : (void *)&fd;
        union { int32_t small; int64_t large; void *pointer; } result = {.large = 123};
        refuse = true;
        native_call(native_find(names[i]), arguments, &result);
        assert(!refuse);
        if (i == 2 || i == 3 || i == 4 || i == 6) assert(!result.pointer);
        else if (i == 8 || i == 9) assert(result.large == -1);
        else assert(result.small == -1);
        int32_t error;
        native_call(native_find("io_last_error"), NULL, &error);
        assert(error == ENOMEM && lseek(fd, 0, SEEK_CUR) == 0 && fcntl(fd, F_GETFD) >= 0);
    }
    int32_t result;
    native_call(native_find("io_read_char"), &fd, &result);
    assert(result == 'a'); /* failure paths released table lock and left no stale entry */
    refuse = true;
    native_call(native_find("io_read_char"), &fd, &result);
    assert(result == 'b' && refuse); /* retained read-ahead needs no allocation */
    refuse = false;
    native_call(native_find("io_close"), &fd, &result);
    assert(result == 0);
    puts("descriptor state allocation failure preserves descriptors, offsets and typed native results");
    return 0;
}

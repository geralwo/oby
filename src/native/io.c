#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <pthread.h>
#include <poll.h>
#include <fcntl.h>
#include <dirent.h>
#include <sys/stat.h>
#include "native/io.h"
#include "native/native.h"
#include "core/array.h"
#include "core/os.h"
#include "core/string.h"
#include "core/context.h"

/*
 * I/O natives: file descriptors, filesystem queries, and buffered reading.
 *
 *   read(int fd, byte[] buf, int count) -> int       read(2); may be short
 *   io_read_full(int fd, byte[] buf, int count) -> int
 *                                                    fill buf or stop at EOF
 *   io_read_string(int fd, int count) -> String      the same, into a String
 *   io_read_bytes(int fd, int count) -> byte[]       the same, as raw bytes
 *   io_read_line(int fd) -> String                   one line with its newline
 *   io_read_char(int fd) -> int                      -1 at end of file
 *   io_read_all(int fd) -> String
 *   write(int fd, byte[] buf, int count) -> int
 *   io_open(String path, io::Open flags) -> int
 *   io_close(int fd) -> int
 *   io_seek(int fd, int64 offset, io::Seek whence) -> int64
 *   io_tell(int fd) -> int64
 *   io_size(String path) -> int64                    -1 on failure
 *   io_fd_size(int fd) -> int64                      -1 on failure
 *   io_exists(String path) -> int
 *   io_is_dir(String path) -> int
 *   io_remove(String path) -> int                    unlink
 *   io_rename(String from, String to) -> int
 *   io_mkdir(String path) -> int
 *   io_rmdir(String path) -> int
 *   io_read_dir(String path) -> String[]
 *   io_is_tty(int fd) -> int
 *   io_cwd() -> String                               the working directory
 *   io_getenv(String name) -> String                 null when unset
 *   io_last_error() -> int                           errno of the last failure
 *
 * `read_line` and `read_char` read through a per-fd buffer so they can be
 * mixed with `read` on one handle; `seek`/`tell` account for the buffered
 * bytes instead of exposing the read-ahead position.
 */

/* Must match io::Open in src/prelude/io.oby. */
#define OBY_OPEN_ACCESS_MASK 3
#define OBY_OPEN_WRITE  1
#define OBY_OPEN_RDWR   2
#define OBY_OPEN_CREATE 4
#define OBY_OPEN_TRUNC  8
#define OBY_OPEN_APPEND 16
#define OBY_OPEN_EXCL   32

/* ------------------------------------------------------------------ */
/* Read buffers                                                        */
/* ------------------------------------------------------------------ */

#define IO_READ_BUF   4096

typedef struct ReadBuf {
    struct ReadBuf *next;
    pthread_mutex_t mutex;
    size_t users;      /* active and waiting calls; guarded by reads_mutex */
    int fd;
    size_t len, pos;   /* buffered bytes are [pos, len) */
    uint8_t buf[IO_READ_BUF];
} ReadBuf;

static pthread_mutex_t reads_mutex = PTHREAD_MUTEX_INITIALIZER;
static ReadBuf *g_reads;

/* Pin before waiting for this descriptor. Never hold the table mutex over an
   operation or a descriptor-lock wait: unrelated descriptors must progress. */
static ReadBuf *readbuf_acquire(int fd) {
    pthread_mutex_lock(&reads_mutex);
    ReadBuf *rb = g_reads;
    while (rb && rb->fd != fd) rb = rb->next;
    if (!rb) {
        rb = calloc(1, sizeof *rb);
        if (rb) {
            int error = pthread_mutex_init(&rb->mutex, NULL);
            if (error) { free(rb); rb = NULL; errno = error; }
            else { rb->fd = fd; rb->next = g_reads; g_reads = rb; }
        }
    }
    if (rb) rb->users++;
    pthread_mutex_unlock(&reads_mutex);
    if (rb) pthread_mutex_lock(&rb->mutex);
    return rb;
}

/* Calls using these helpers already own a pin and the descriptor mutex. */
static ReadBuf *readbuf_find(int fd) {
    pthread_mutex_lock(&reads_mutex);
    ReadBuf *rb = g_reads;
    while (rb && rb->fd != fd) rb = rb->next;
    pthread_mutex_unlock(&reads_mutex);
    return rb;
}

static void readbuf_release(ReadBuf *rb) {
    pthread_mutex_unlock(&rb->mutex);
    pthread_mutex_lock(&reads_mutex);
    if (--rb->users == 0 && rb->pos == rb->len) {
        ReadBuf **link = &g_reads;
        while (*link != rb) link = &(*link)->next;
        *link = rb->next;
        pthread_mutex_destroy(&rb->mutex);
        free(rb);
    }
    pthread_mutex_unlock(&reads_mutex);
}

static size_t readbuf_avail(const ReadBuf *rb) {
    return rb->len - rb->pos;
}

/* Refill an empty slot. Returns bytes read, 0 at end of file, -1 on error. */
static ssize_t readbuf_fill(ReadBuf *rb) {
    rb->len = rb->pos = 0;
    ssize_t n = read(rb->fd, rb->buf, IO_READ_BUF);
    if (n > 0) rb->len = (size_t)n;
    return n;
}

static void readbuf_drop(int fd) {
    ReadBuf *rb = readbuf_find(fd);
    if (rb) {
        rb->len = rb->pos = 0;
    }
}

/* ------------------------------------------------------------------ */
/* Buffered stdout                                                     */
/* ------------------------------------------------------------------ */

#define OUT_BUF 8192

/* stdout is one process resource: share its ordering and serialize whole writes,
   rather than give each VM a buffer whose flush could reorder another VM. */
static pthread_mutex_t out_mutex = PTHREAD_MUTEX_INITIALIZER;
static char g_out[OUT_BUF];
static size_t g_out_len = 0;
static int g_out_line_buffered = -1;   /* set on first use: isatty(1) */

static void out_flush_unlocked(void) {
    size_t off = 0;
    while (off < g_out_len) {
        ssize_t n = write(STDOUT_FILENO, g_out + off, g_out_len - off);
        if (n <= 0) break;   /* a broken pipe: drop the rest */
        off += (size_t)n;
    }
    g_out_len = 0;
}

void io_out_flush(void) {
    pthread_mutex_lock(&out_mutex);
    out_flush_unlocked();
    pthread_mutex_unlock(&out_mutex);
}

static void out_write_direct(const char *buf, size_t n) {
    size_t off = 0;
    while (off < n) {
        ssize_t w = write(STDOUT_FILENO, buf + off, n - off);
        if (w <= 0) return;
        off += (size_t)w;
    }
}

void io_out_write(const char *buf, size_t n) {
    if (!n) return;
    pthread_mutex_lock(&out_mutex);
    if (g_out_line_buffered < 0) {
        g_out_line_buffered = isatty(STDOUT_FILENO) == 1;
        atexit(io_out_flush);   /* whatever was buffered must go out */
    }
    if (n >= OUT_BUF) {                  /* too big to buffer */
        out_flush_unlocked();
        out_write_direct(buf, n);
        pthread_mutex_unlock(&out_mutex);
        return;
    }
    if (g_out_len + n > OUT_BUF) out_flush_unlocked();
    memcpy(g_out + g_out_len, buf, n);
    g_out_len += n;
    if (g_out_line_buffered && memchr(buf, '\n', n)) out_flush_unlocked();
    pthread_mutex_unlock(&out_mutex);
}

/* The argument blocks, matching the registered signatures. */
typedef struct { String *s; } str_args;
typedef struct { int32_t fd; Array *buf; int32_t count; } read_args;
typedef struct { int32_t fd; int32_t count; } fd_count_args;
typedef struct { int32_t fd; } fd_args;
typedef struct { String *path; int32_t flags; } open_args;
typedef struct { int32_t fd; int64_t offset; int32_t whence; } seek_args;
typedef struct { String *from, *to; } rename_args;

/* io_print(String s) -> void : append to the buffered stdout (what `print`,
   `io::print` and `Terminal::print` all are). */
static void nat_print(void *args, void *result) {
    (void)result;
    str_args *a = args;
    if (a->s) io_out_write(string_data(a->s), a->s->length);
}

/* io_flush() -> void : make everything `print` has buffered visible now. */
static void nat_flush(void *args, void *result) {
    (void)args;
    (void)result;
    io_out_flush();
}

/* ------------------------------------------------------------------ */
/* Helpers                                                             */
/* ------------------------------------------------------------------ */

/* A `byte[]` argument's raw bytes. */
static void *array_bytes(Array *arr) {
    return arr ? arr->buffer : NULL;
}

/* The path argument's bytes. `string_data` is already NUL-terminated and the
   syscalls never write to it, so there is nothing to copy; a null String (the
   type allows it) has no bytes, which the callers treat as a failure. */
static const char *path_arg(const String *s) {
    return s ? string_data(s) : NULL;
}

/* Append to a line buffer that starts on the stack: the first growth moves it
   to the heap (`*heap` says whether `*buf` is already heap memory). */
static int line_append(char **buf, size_t *len, size_t *cap, int *heap,
                       const void *src, size_t n) {
    if (*len + n > *cap) {
        size_t cap2 = *cap ? *cap : 128;
        while (cap2 < *len + n) cap2 *= 2;
        char *p;
        if (*heap) {
            p = (char *)realloc(*buf, cap2);
        } else {
            p = (char *)malloc(cap2);
            if (p) memcpy(p, *buf, *len);
        }
        if (!p) return -1;
        *buf = p;
        *cap = cap2;
        *heap = 1;
    }
    memcpy(*buf + *len, src, n);
    *len += n;
    return 0;
}

/* `io_last_error`: the errno of the most recent io call that reported failure.
   Not cleared by later successes, like C's errno. */
#define g_last_error (runtime_context_current()->io_error)

void *io_fail_null(void) {
    g_last_error = errno;
    return NULL;
}

int32_t io_fail_i32(void) {
    g_last_error = errno;
    return -1;
}

/* ------------------------------------------------------------------ */
/* Reading                                                             */
/* ------------------------------------------------------------------ */

/* Serve the buffered bytes first, then read(2) the rest. */
static size_t read_serve_buffered(int fd, void *buf, size_t count) {
    ReadBuf *rb = readbuf_find(fd);
    if (!rb || readbuf_avail(rb) == 0) return 0;
    size_t take = readbuf_avail(rb);
    if (take > count) take = count;
    memcpy(buf, rb->buf + rb->pos, take);
    rb->pos += take;
    return take;
}

/* The terminal decoder participates in stdin's buffered stream. Keep readiness
   checking and read under one descriptor lock so another native reader cannot
   consume the readiness event between poll and read. */
ssize_t io_stdin_read(void *buf, size_t count, int timeout_ms) {
    if (!count) return 0;
    ReadBuf *rb = readbuf_acquire(STDIN_FILENO);
    if (!rb) { io_fail_i32(); return -1; }
    ssize_t got = (ssize_t)read_serve_buffered(STDIN_FILENO, buf, count);
    if (!got) {
        struct pollfd descriptor = {STDIN_FILENO, POLLIN, 0};
        int ready = poll(&descriptor, 1, timeout_ms);
        got = ready > 0 ? read(STDIN_FILENO, buf, count) : ready;
    }
    if (got < 0) io_fail_i32();
    readbuf_release(rb);
    return got;
}

/* read(int fd, byte[] buf, int count) -> int : read(2); may be a short read.
   Reading from stdin flushes buffered output first, so a prompt is on screen
   before the read blocks. */
static void nat_read(void *args, void *result) {
    read_args *a = args;
    void *buf = array_bytes(a->buf);
    int64_t want = a->count;
    if (want < 0 || !buf) { *(int32_t *)result = -1; return; }
    size_t count = (size_t)want;
    if (a->fd == STDIN_FILENO) io_out_flush();

    size_t got = read_serve_buffered(a->fd, buf, count);
    if (got < count) {
        ssize_t n = read(a->fd, (char *)buf + got, count - got);
        if (n < 0) { *(int32_t *)result = got > 0 ? (int32_t)got : io_fail_i32(); return; }
        got += (size_t)n;
    }
    *(int32_t *)result = (int32_t)got;
}

/* io_read_full(int fd, byte[] buf, int count) -> int : fill `count` bytes,
   stopping early only at end of file or error. What `File::read` uses. */
static void nat_read_full(void *args, void *result) {
    read_args *a = args;
    void *buf = array_bytes(a->buf);
    int64_t want = a->count;
    if (want < 0 || !buf) { *(int32_t *)result = -1; return; }
    size_t count = (size_t)want;

    size_t got = read_serve_buffered(a->fd, buf, count);
    while (got < count) {
        ssize_t n = read(a->fd, (char *)buf + got, count - got);
        if (n < 0) {
            if (got > 0) break;
            *(int32_t *)result = io_fail_i32();
            return;
        }
        if (n == 0) break;
        got += (size_t)n;
    }
    *(int32_t *)result = (int32_t)got;
}

/* A fresh zeroed byte[] of `count` bytes; null on failure. */
static Array *new_bytes(size_t count) {
    Array *a = array_new(1);
    if (!a) return NULL;
    if (count > 0) {
        if (array_reserve(a, count) != 0) {
            array_free(a);
            return NULL;
        }
        memset(a->buffer, 0, count);
    }
    array_set_length(a, count);
    return a;
}

/* Read up to `count` bytes into a fresh buffer, filling it unless the file
   ends. Returns the byte count, or -1 when nothing could be read. */
static ssize_t read_new(int fd, void *buf, size_t count) {
    size_t got = read_serve_buffered(fd, buf, count);
    while (got < count) {
        ssize_t n = read(fd, (char *)buf + got, count - got);
        if (n < 0) {
            if (got == 0) return -1;
            break;
        }
        if (n == 0) break;
        got += (size_t)n;
    }
    return (ssize_t)got;
}

/* io_read_string(int fd, int count) -> String : fill a fresh String; "" at end
   of file, null on error. */
static void nat_read_string(void *args, void *result) {
    fd_count_args *a = args;
    int64_t want = a->count;
    if (want < 0) { *(String **)result = NULL; return; }
    size_t count = (size_t)want;
    /* Read straight into the result: the String's own bytes are the buffer. */
    String *s = string_alloc(count);
    if (!s) { *(String **)result = NULL; return; }
    ssize_t got = read_new(a->fd, string_data_mut(s), count);
    if (got < 0) {
        string_free(s);
        *(String **)result = io_fail_null();
        return;
    }
    string_finalize(s, (size_t)got);
    *(String **)result = s;
}

/* io_read_bytes(int fd, int count) -> byte[] : fill a fresh byte[]; null at
   end of file or on error. */
static void nat_read_bytes(void *args, void *result) {
    fd_count_args *a = args;
    int64_t want = a->count;
    if (want < 0) { *(Array **)result = NULL; return; }
    size_t count = (size_t)want;
    Array *arr = new_bytes(count);
    if (!arr) { *(Array **)result = NULL; return; }
    ssize_t got = read_new(a->fd, arr->buffer, count);
    if (got < 0) {
        array_free(arr);
        *(Array **)result = io_fail_null();
        return;
    }
    if (got == 0) {
        array_free(arr);
        *(Array **)result = NULL;
        return;
    }
    array_set_length(arr, (size_t)got);
    *(Array **)result = arr;
}

/* io_read_line(int fd) -> String : one line including its newline, which is
   what `write` would give back; null at end of file (a last line without a
   newline comes back without one). Line endings are not interpreted here —
   `String::lines` splits text, `String::chomp` strips one ending. */
static void nat_read_line(void *args, void *result) {
    fd_args *a = args;
    ReadBuf *rb = readbuf_find(a->fd);

    /* Most lines are short: scan into a stack buffer, and only a longer line
       moves to the heap. */
    char stack_buf[512];
    char *line = stack_buf;
    size_t cap = sizeof stack_buf, len = 0;
    int heap = 0;

    int eof = 0;
    for (;;) {
        if (readbuf_avail(rb) == 0) {
            ssize_t n = readbuf_fill(rb);
            if (n < 0) {
                if (heap) free(line);
                *(String **)result = io_fail_null();
                return;
            }
            if (n == 0) {
                eof = 1;
                break;
            }
        }
        size_t i = rb->pos;
        while (i < rb->len && rb->buf[i] != '\n') i++;
        size_t take = i - rb->pos;
        if (i < rb->len) take++;   /* the newline is part of the line */
        if (line_append(&line, &len, &cap, &heap, rb->buf + rb->pos, take) != 0) {
            if (heap) free(line);
            *(String **)result = NULL;
            return;
        }
        rb->pos = (i < rb->len) ? i + 1 : i;
        if (i < rb->len) break;   /* found the newline */
    }
    if (len == 0 && eof) {
        if (heap) free(line);
        *(String **)result = NULL;
        return;
    }
    String *s = string_new_len(line, len);
    if (heap) free(line);
    *(String **)result = s;
}

/* io_read_char(int fd) -> int : one byte, or -1 at end of file/error. */
static void nat_read_char(void *args, void *result) {
    fd_args *a = args;
    ReadBuf *rb = readbuf_find(a->fd);
    if (readbuf_avail(rb) == 0) {
        ssize_t n = readbuf_fill(rb);
        if (n <= 0) {
            *(int32_t *)result = n < 0 ? io_fail_i32() : -1;
            return;
        }
    }
    *(int32_t *)result = (int32_t)rb->buf[rb->pos++];
}

/* io_read_all(int fd) -> String : the buffered bytes plus everything to the
   end of the file (null on failure). */
static void nat_read_all(void *args, void *result) {
    fd_args *a = args;
    int fd = a->fd;

    /* A regular file's remaining size is known, so the result is sized exactly
       and read into; a pipe or terminal has no size, so it starts at 4 KB and
       grows. */
    ReadBuf *rb = readbuf_find(fd);
    size_t buffered = rb ? readbuf_avail(rb) : 0;
    size_t cap = 4096;
    int exact = 0;
    struct stat st;
    if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode)) {
        off_t pos = lseek(fd, 0, SEEK_CUR);
        if (pos >= 0 && st.st_size >= pos) {
            cap = (size_t)(st.st_size - pos) + buffered;
            exact = 1;
        }
    }

    String *s = string_alloc(cap);
    if (!s) { *(String **)result = NULL; return; }
    size_t len = 0;

    if (buffered > 0) {
        memcpy(string_data_mut(s), rb->buf + rb->pos, buffered);
        len = buffered;
        rb->pos = rb->len;
    }
    for (;;) {
        if (len == cap) {
            if (exact) break;   /* a regular file: that was all of it */
            String *p = string_reserve(s, cap ? cap * 2 : 4096);
            if (!p) {
                string_free(s);
                *(String **)result = NULL;
                return;
            }
            s = p;
            cap = cap ? cap * 2 : 4096;
        }
        ssize_t n = read(fd, string_data_mut(s) + len, cap - len);
        if (n <= 0) break;
        len += (size_t)n;
    }
    string_finalize(s, len);
    *(String **)result = s;
}

/* ------------------------------------------------------------------ */
/* Writing                                                             */
/* ------------------------------------------------------------------ */

/* write(int fd, byte[] buf, int count) -> int : write(2). A write to stdout
   goes out after whatever `print` has buffered, so order is kept. */
static void nat_write(void *args, void *result) {
    read_args *a = args;
    const void *buf = array_bytes(a->buf);
    size_t count = (size_t)a->count;
    bool stdout_write = a->fd == STDOUT_FILENO;
    if (stdout_write) {
        pthread_mutex_lock(&out_mutex);
        out_flush_unlocked();
    }
    ssize_t n = write(a->fd, buf, count);
    *(int32_t *)result = n < 0 ? io_fail_i32() : (int32_t)n;
    if (stdout_write) pthread_mutex_unlock(&out_mutex);
}

/* ------------------------------------------------------------------ */
/* Descriptors                                                         */
/* ------------------------------------------------------------------ */

/* io_open(String path, io::Open flags) -> int : open(2) with the flag bits. */
static void nat_open(void *args, void *result) {
    open_args *a = args;
    const char *path = path_arg(a->path);
    if (!path) { *(int32_t *)result = -1; return; }
    int64_t flags = a->flags;
    int access = (int)(flags & OBY_OPEN_ACCESS_MASK);
    int oflags = (access == OBY_OPEN_WRITE) ? O_WRONLY
               : (access == OBY_OPEN_RDWR) ? O_RDWR
               : O_RDONLY;
    if (flags & OBY_OPEN_CREATE) oflags |= O_CREAT;
    if (flags & OBY_OPEN_TRUNC) oflags |= O_TRUNC;
    if (flags & OBY_OPEN_APPEND) oflags |= O_APPEND;
    if (flags & OBY_OPEN_EXCL) oflags |= O_EXCL;
    int fd = open(path, oflags, 0644);
    *(int32_t *)result = fd < 0 ? io_fail_i32() : fd;
}

/* io_close(int fd) -> int : close(2), dropping any buffered input. */
static void nat_close(void *args, void *result) {
    fd_args *a = args;
    readbuf_drop(a->fd);
    *(int32_t *)result = close(a->fd) != 0 ? io_fail_i32() : 0;
}

/* io_seek(int fd, int64 offset, io::Seek whence) -> int64 */
static void nat_seek(void *args, void *result) {
    seek_args *a = args;
    off_t off = (off_t)a->offset;
    int whence = a->whence;
    ReadBuf *rb = readbuf_find(a->fd);
    if (rb && readbuf_avail(rb) > 0 && whence == SEEK_CUR)
        off -= (off_t)readbuf_avail(rb);
    off_t r = lseek(a->fd, off, whence);
    if (r >= 0) readbuf_drop(a->fd);
    *(int64_t *)result = r < 0 ? (int64_t)io_fail_i32() : (int64_t)r;
}

/* io_tell(int fd) -> int64 : the logical position, buffered bytes included. */
static void nat_tell(void *args, void *result) {
    fd_args *a = args;
    off_t cur = lseek(a->fd, 0, SEEK_CUR);
    if (cur < 0) { *(int64_t *)result = (int64_t)io_fail_i32(); return; }
    ReadBuf *rb = readbuf_find(a->fd);
    if (rb) cur -= (off_t)readbuf_avail(rb);
    *(int64_t *)result = (int64_t)cur;
}

/* io_is_tty(int fd) -> int */
typedef struct { int32_t fd; } is_tty_args;

static void nat_is_tty(void *args, void *result) {
    is_tty_args *a = args;
    *(int32_t *)result = isatty(a->fd) == 1;
}

/* ------------------------------------------------------------------ */
/* Filesystem                                                          */
/* ------------------------------------------------------------------ */

/* io_size(String path) -> int64 : stat; -1 on failure. */
static void nat_size(void *args, void *result) {
    str_args *a = args;
    const char *path = path_arg(a->s);
    if (!path) { *(int64_t *)result = -1; return; }
    struct stat st;
    if (stat(path, &st) != 0) { *(int64_t *)result = (int64_t)io_fail_i32(); return; }
    *(int64_t *)result = (int64_t)st.st_size;
}

/* io_fd_size(int fd) -> int64 : fstat; -1 on failure. */
static void nat_fd_size(void *args, void *result) {
    fd_args *a = args;
    struct stat st;
    if (fstat(a->fd, &st) != 0) { *(int64_t *)result = (int64_t)io_fail_i32(); return; }
    *(int64_t *)result = (int64_t)st.st_size;
}

/* io_exists(String path) -> int */
static void nat_exists(void *args, void *result) {
    str_args *a = args;
    const char *path = path_arg(a->s);
    *(int32_t *)result = path && access(path, F_OK) == 0;
}

/* io_is_dir(String path) -> int */
static void nat_is_dir(void *args, void *result) {
    str_args *a = args;
    const char *path = path_arg(a->s);
    struct stat st;
    *(int32_t *)result = path && stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

/* io_remove(String path) -> int : unlink(2). */
static void nat_remove(void *args, void *result) {
    str_args *a = args;
    const char *path = path_arg(a->s);
    if (!path) { *(int32_t *)result = -1; return; }
    *(int32_t *)result = unlink(path) != 0 ? io_fail_i32() : 0;
}

/* io_rename(String from, String to) -> int */
static void nat_rename(void *args, void *result) {
    rename_args *a = args;
    const char *from = path_arg(a->from);
    const char *to = path_arg(a->to);
    if (!from || !to) { *(int32_t *)result = -1; return; }
    *(int32_t *)result = rename(from, to) != 0 ? io_fail_i32() : 0;
}

/* io_mkdir(String path) -> int : one directory, mode 0755. */
static void nat_mkdir(void *args, void *result) {
    str_args *a = args;
    const char *path = path_arg(a->s);
    if (!path) { *(int32_t *)result = -1; return; }
    *(int32_t *)result = mkdir(path, 0755) != 0 ? io_fail_i32() : 0;
}

/* io_rmdir(String path) -> int : removes an empty directory. */
static void nat_rmdir(void *args, void *result) {
    str_args *a = args;
    const char *path = path_arg(a->s);
    if (!path) { *(int32_t *)result = -1; return; }
    *(int32_t *)result = rmdir(path) != 0 ? io_fail_i32() : 0;
}

/* io_read_dir(String path) -> String[] : entry names, without "." and "..",
   in readdir order; null when the directory cannot be opened. */
static void nat_read_dir(void *args, void *result) {
    str_args *a = args;
    const char *path = path_arg(a->s);
    if (!path) { *(Array **)result = NULL; return; }
    DIR *d = opendir(path);
    if (!d) { *(Array **)result = io_fail_null(); return; }

    Array *out = array_new(sizeof(String *));
    if (!out) {
        closedir(d);
        *(Array **)result = NULL;
        return;
    }
    /* A modest reserve: the count is unknown up front, but most directories
       are small, so this skips the first few growth reallocs. */
    array_reserve(out, 8);
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) continue;
        String *s = string_new_len(e->d_name, strlen(e->d_name));
        if (!s) continue;
        array_push(out, &s);
    }
    closedir(d);
    *(Array **)result = out;
}

/* ------------------------------------------------------------------ */
/* Process context                                                     */
/* ------------------------------------------------------------------ */

/* io_args() -> String[] : the process's command line — how the binary was
   invoked, then the script and its arguments. */
static void nat_args(void *args, void *result) {
    (void)args;
    Array *out = array_new(sizeof(String *));
    if (!out) { *(Array **)result = NULL; return; }
    /* The count is known: reserve it, so the pushes never grow. */
    array_reserve(out, (size_t)os_args_count());
    for (int i = 0; i < os_args_count(); i++) {
        const char *value = os_arg(i);
        if (!value) continue;
        String *s = string_new(value);
        if (!s) continue;
        array_push(out, &s);
    }
    *(Array **)result = out;
}

/* io_exit(int exitcode) -> void: terminate the process through the normal C
   exit path, including buffered output and terminal restoration handlers. */
static void nat_exit(void *args, void *result) {
    (void)result;
    int32_t exitcode;
    memcpy(&exitcode, args, sizeof exitcode);
    exit((int)exitcode);
}

/* io_cwd() -> String : the working directory, or null. */
static void nat_cwd(void *args, void *result) {
    (void)args;
    size_t cap = 256;
    for (;;) {
        char *buf = (char *)malloc(cap);
        if (!buf) { *(String **)result = NULL; return; }
        if (getcwd(buf, cap)) {
            String *s = string_new(buf);
            free(buf);
            *(String **)result = s;
            return;
        }
        free(buf);
        if (errno != ERANGE) { *(String **)result = io_fail_null(); return; }
        cap *= 2;
    }
}

/* io_getenv(String name) -> String : a variable's value, or null when it is
   not set (an empty value is ""). */
static void nat_getenv(void *args, void *result) {
    str_args *a = args;
    const char *name = path_arg(a->s);
    if (!name) { *(String **)result = NULL; return; }
    char *v = getenv(name);
    if (!v) { *(String **)result = NULL; return; }
    *(String **)result = string_new(v);
}

/* io_last_error() -> int : the errno of the most recent io call that reported
   failure (0 before any failure; not cleared by later successes). */
static void nat_last_error(void *args, void *result) {
    (void)args;
    *(int32_t *)result = (int32_t)g_last_error;
}

/* All these argument blocks start with the descriptor. Copy it before dispatch:
   the VM aliases arguments and results. Whole-call exclusion also protects the
   logical offset when reads, seeks, tell, and close are mixed. Raw writes stay
   outside this lock so a blocked socket read cannot prevent a duplex write. */
#define FD_NATIVE(name, result_type, failure) \
    static void locked_##name(void *args, void *result) { \
        int32_t fd; memcpy(&fd, args, sizeof fd); \
        ReadBuf *rb = readbuf_acquire(fd); \
        if (!rb) { result_type value = (failure); memcpy(result, &value, sizeof value); return; } \
        name(args, result); \
        readbuf_release(rb); \
    }
FD_NATIVE(nat_read, int32_t, io_fail_i32())
FD_NATIVE(nat_read_full, int32_t, io_fail_i32())
FD_NATIVE(nat_read_string, void *, io_fail_null())
FD_NATIVE(nat_read_bytes, void *, io_fail_null())
FD_NATIVE(nat_read_line, void *, io_fail_null())
FD_NATIVE(nat_read_char, int32_t, io_fail_i32())
FD_NATIVE(nat_read_all, void *, io_fail_null())
FD_NATIVE(nat_close, int32_t, io_fail_i32())
FD_NATIVE(nat_seek, int64_t, io_fail_i32())
FD_NATIVE(nat_tell, int64_t, io_fail_i32())
#undef FD_NATIVE

void io_register_natives(void) {
    native_add("read", locked_nat_read, "(int, byte[], int) -> int");
    native_add("io_read_full", locked_nat_read_full, "(int, byte[], int) -> int");
    native_add("io_read_string", locked_nat_read_string, "(int, int) -> String");
    native_add("io_read_bytes", locked_nat_read_bytes, "(int, int) -> byte[]");
    native_add("io_read_line", locked_nat_read_line, "(int) -> String");
    native_add("io_read_char", locked_nat_read_char, "(int) -> int");
    /* write(2) reads the buffer for the call; nothing is retained. */
    native_add_borrowing("write", nat_write, "(int, byte[], int) -> int", false);
    native_add("io_read_all", locked_nat_read_all, "(int) -> String");
    native_add("io_open", nat_open, "(String, io::Open) -> int");
    native_add("io_close", locked_nat_close, "(int) -> int");
    native_add("io_seek", locked_nat_seek, "(int, int64, io::Seek) -> int64");
    native_add("io_tell", locked_nat_tell, "(int) -> int64");
    native_add("io_is_tty", nat_is_tty, "(int) -> int");
    native_add("io_size", nat_size, "(String) -> int64");
    native_add("io_fd_size", nat_fd_size, "(int) -> int64");
    native_add("io_exists", nat_exists, "(String) -> int");
    native_add("io_is_dir", nat_is_dir, "(String) -> int");
    native_add("io_remove", nat_remove, "(String) -> int");
    native_add("io_rename", nat_rename, "(String, String) -> int");
    native_add("io_mkdir", nat_mkdir, "(String) -> int");
    native_add("io_rmdir", nat_rmdir, "(String) -> int");
    native_add("io_read_dir", nat_read_dir, "(String) -> String[]");
    native_add("io_cwd", nat_cwd, "() -> String");
    native_add("io_getenv", nat_getenv, "(String) -> String");
    native_add("io_last_error", nat_last_error, "() -> int");
    native_add("io_args", nat_args, "() -> String[]");
    native_add_borrowing("io_print", nat_print, "(String) -> void", false);
    native_add("io_flush", nat_flush, "() -> void");
    native_add("io_exit", nat_exit, "(int) -> void");
}

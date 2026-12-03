#define _XOPEN_SOURCE 700
#include <assert.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <unistd.h>
#include "native/io.h"
#include "native/native.h"

static void mode(const char *name, int32_t on) { native_call(native_find(name), &on, NULL); }
static void close_native(int32_t fd) {
    native_call(native_find("io_close"), &fd, &fd);
    assert(fd == 0);
}
enum { WORKERS = 6, ROUNDS = 120 };
static pthread_barrier_t start;
static void *mode_worker(void *argument) {
    (void)argument;
    pthread_barrier_wait(&start);
    for (unsigned i = 0; i < ROUNDS; i++) {
        mode("term_raw_mode", 1); mode("term_mouse_mode", 1);
        mode("term_alt_screen", 1); mode("term_no_wrap", 1);
        mode("term_raw_mode", 0); mode("term_mouse_mode", 0);
        mode("term_alt_screen", 0); mode("term_no_wrap", 0);
        native_call(native_find("term_restore"), NULL, NULL);
    }
    return NULL;
}
static void workers(void *(*entry)(void *), void *argument) {
    pthread_t threads[WORKERS];
    assert(!pthread_barrier_init(&start, NULL, WORKERS));
    for (unsigned i = 0; i < WORKERS; i++) assert(!pthread_create(&threads[i], NULL, entry, argument));
    for (unsigned i = 0; i < WORKERS; i++) assert(!pthread_join(threads[i], NULL));
    pthread_barrier_destroy(&start);
}
int main(void) {
    native_register_std();
    io_out_flush();
    int saved_input = dup(STDIN_FILENO), saved_output = dup(STDOUT_FILENO);
    int sink = open("/dev/null", O_WRONLY);
    assert(saved_input >= 0 && saved_output >= 0 && sink >= 0 && dup2(sink, STDOUT_FILENO) >= 0);
    close(sink);
    int master = posix_openpt(O_RDWR | O_NOCTTY);
    assert(master >= 0 && !grantpt(master) && !unlockpt(master));
    int slave = open(ptsname(master), O_RDWR | O_NOCTTY);
    assert(slave >= 0 && dup2(slave, STDIN_FILENO) >= 0);
    struct termios original, changed;
    assert(!tcgetattr(STDIN_FILENO, &original));
    mode("term_raw_mode", 1);
    assert(!tcgetattr(STDIN_FILENO, &changed) && !(changed.c_lflag & (ICANON | ECHO)));
    mode("term_raw_mode", 0);
    workers(mode_worker, NULL);
    native_call(native_find("term_restore"), NULL, NULL);
    assert(!tcgetattr(STDIN_FILENO, &changed));
    assert(original.c_iflag == changed.c_iflag && original.c_oflag == changed.c_oflag &&
        original.c_cflag == changed.c_cflag && original.c_lflag == changed.c_lflag &&
        !memcmp(original.c_cc, changed.c_cc, sizeof original.c_cc));
    close_native(STDIN_FILENO);
    close(slave); close(master);

    assert(dup2(saved_input, STDIN_FILENO) >= 0);
    close(saved_input);
    /* Exit-time terminal restoration still targets the sink, never the user's
       terminal. The test report goes through the saved output descriptor. */
    dprintf(saved_output, "concurrent terminal mode changes restore PTY state\n");
    close(saved_output);
    return 0;
}

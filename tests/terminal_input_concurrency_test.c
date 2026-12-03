#define _XOPEN_SOURCE 700
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <unistd.h>
#include "core/string.h"
#include "native/input.h"
#include "native/io.h"
#include "native/native.h"

static void mode(const char *name, int32_t on) { native_call(native_find(name), &on, NULL); }
static int32_t query(const char *name, int32_t input) {
    native_call(native_find(name), &input, &input);
    return input;
}
static String *text(void) {
    String *result = NULL;
    native_call(native_find("input_text"), NULL, &result);
    return result;
}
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
static void *input_worker(void *argument) {
    int fd = *(int *)argument;
    pthread_barrier_wait(&start);
    const char *queries[] = {"input_is_key_pressed", "input_mods", "input_mouse_x", "input_mouse_y",
        "input_mouse_clicked", "input_mouse_released", "input_mouse_down", "input_mouse_dragged", "input_mouse_wheel"};
    for (unsigned i = 0; i < ROUNDS; i++) {
        ssize_t written = write(fd, "ab", 2);
        assert(written == 2 || (written == -1 && errno == EAGAIN));
        assert(query(i % 2 ? "input_poll" : "input_wait", 0) >= 0);
        String *snapshot = text();
        if (snapshot) {
            for (size_t j = 0; j < snapshot->length; j++)
                assert(string_data(snapshot)[j] == 'a' || string_data(snapshot)[j] == 'b');
            string_free(snapshot);
        }
        for (size_t j = 0; j < sizeof queries / sizeof *queries; j++) (void)query(queries[j], 'a');
        if (i % 7 == 0) input_shutdown();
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

    int pipes[2];
    assert(!pipe(pipes) && dup2(pipes[0], STDIN_FILENO) >= 0);
    if (pipes[0] != STDIN_FILENO) close(pipes[0]);
    const char events[] = "prefix\nAb\x1b[<0;4;5M";
    assert(write(pipes[1], events, sizeof events - 1) == sizeof events - 1);
    int32_t fd = STDIN_FILENO;
    String *prefix;
    native_call(native_find("io_read_line"), &fd, &prefix);
    assert(prefix && !strcmp(string_data(prefix), "prefix\n"));
    string_free(prefix);
    assert(query("input_poll", 0) == 1); /* decoder consumes descriptor read-ahead */
    String *snapshot = text();
    assert(snapshot && !strcmp(string_data(snapshot), "Ab"));
    string_free(snapshot);
    assert(query("input_is_key_pressed", 'a') == 1 && query("input_mods", 'a') == INPUT_MOD_SHIFT);
    assert(query("input_mouse_clicked", 0) == 1 && query("input_mouse_x", 0) == 3 && query("input_mouse_y", 0) == 4);
    input_shutdown();
    assert(!text() && !query("input_is_key_pressed", 'a') && !query("input_mouse_down", 0));
    assert(fcntl(pipes[1], F_SETFL, O_NONBLOCK) == 0);
    workers(input_worker, &pipes[1]);
    close_native(pipes[1]);
    input_shutdown();
    close_native(STDIN_FILENO);
    assert(dup2(saved_input, STDIN_FILENO) >= 0);
    close(saved_input);
    /* Exit-time terminal restoration still targets the sink, never the user's
       terminal. The test report goes through the saved output descriptor. */
    dprintf(saved_output, "terminal modes restore PTY state; decoder shares read-ahead and synchronizes polling, snapshots and shutdown\n");
    close(saved_output);
    return 0;
}

#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <pthread.h>
#include "native/terminal.h"
#include "native/native.h"
#include "native/io.h"
#include "core/string.h"

/*
 * Terminal natives: modes, cursor, colours, size, and buffered output.
 *
 *   term_raw_mode(int on) -> void       keys arrive immediately, no echo
 *   term_mouse_mode(int on) -> void     SGR mouse reporting on/off
 *   term_alt_screen(int on) -> void     the alternate screen buffer (vim's)
 *   term_no_wrap(int on) -> void        line wrap off/on
 *   term_restore() -> void              undo all of it; also runs at exit
 *   io_print is in io.c: the buffered stdout belongs there
 *   (the flush is `io_flush`, in io.c: the buffer belongs to io)
 *   term_move_to(int x, int y) -> void
 *   term_set_color(int fg, int bg) -> void
 *   term_width() -> int                 columns, 0 when not a terminal
 *   term_height() -> int                rows, 0 when not a terminal
 *
 * Cursor positioning and colours are natives so a redraw loop does not build an
 * interpolated string per cell. Everything here appends to the stdout buffer in
 * `src/native/io.c` (so a cell costs a memcpy, not a syscall) — except
 * `term_restore`, which flushes before the program exits.
 *
 * Input decoding lives in `src/native/input.c`; the clock lives in
 * `src/native/time.c`.
 */

static struct termios g_saved;
static int g_raw = 0;
static int g_mouse = 0;
static int g_alt = 0;      /* the alternate screen buffer is active */
static int g_no_wrap = 0;  /* line wrap is disabled */
static int g_atexit = 0;
static pthread_mutex_t terminal_mutex = PTHREAD_MUTEX_INITIALIZER;

static void emit(const char *buf, int n) {
    if (n > 0) io_out_write(buf, (size_t)n);
}

static void emit_str(const char *s) {
    emit(s, (int)strlen(s));
}

/* Undo every mode this program may have set. Safe to call twice, and safe
   when nothing was set. */
static void terminal_restore(void) {
    pthread_mutex_lock(&terminal_mutex);
    if (g_raw) {
        tcsetattr(STDIN_FILENO, TCSAFLUSH, &g_saved);
        g_raw = 0;
    }
    if (g_mouse) {
        emit_str("\x1b[?1006l\x1b[?1002l");
        g_mouse = 0;
    }
    if (g_no_wrap) {
        emit_str("\x1b[?7h");
        g_no_wrap = 0;
    }
    /* Leave the alternate screen before the reset below, so the reset applies
       to the screen the user returns to — a game that died mid-frame must not
       leave the shell with its colours. */
    if (g_alt) {
        emit_str("\x1b[?1049l");
        g_alt = 0;
    }
    /* Leave the terminal usable even if the program died mid-frame. */
    emit_str("\x1b[0m\x1b[?25h");
    io_out_flush();
    pthread_mutex_unlock(&terminal_mutex);
}

static void ensure_restore_at_exit(void) {
    if (!g_atexit) {
        atexit(terminal_restore);
        g_atexit = 1;
    }
}

typedef struct { int32_t on; } mode_args;
typedef struct { int32_t x, y; } move_to_args;
typedef struct { int32_t fg, bg; } set_color_args;

static void nat_raw_mode(void *args, void *result) {
    (void)result;
    mode_args *a = args;
    if (a->on && !g_raw) {
        if (tcgetattr(STDIN_FILENO, &g_saved) == 0) {
            struct termios raw = g_saved;
            raw.c_lflag &= (tcflag_t)~(ICANON | ECHO);
            raw.c_cc[VMIN] = 0;
            raw.c_cc[VTIME] = 0;
            if (tcsetattr(STDIN_FILENO, TCSAFLUSH, &raw) == 0) {
                g_raw = 1;
                ensure_restore_at_exit();
            }
        }
    } else if (!a->on && g_raw) {
        tcsetattr(STDIN_FILENO, TCSAFLUSH, &g_saved);
        g_raw = 0;
    }
}

static void nat_mouse_mode(void *args, void *result) {
    (void)result;
    mode_args *a = args;
    if (a->on && !g_mouse) {
        /* 1002: report presses, releases, and motion while a button is held.
           1006: SGR coordinates (no 223-column limit). */
        emit_str("\x1b[?1002h\x1b[?1006h");
        g_mouse = 1;
        ensure_restore_at_exit();
    } else if (!a->on && g_mouse) {
        emit_str("\x1b[?1006l\x1b[?1002l");
        g_mouse = 0;
    }
}

static void nat_restore(void *args, void *result) {
    (void)args;
    (void)result;
    terminal_restore();
}

/* The alternate screen buffer: what a full-screen program (vim, less) uses so
   the shell's scrollback and prompt come back untouched. 1049 saves the cursor
   and switches; leaving restores both. */
static void nat_alt_screen(void *args, void *result) {
    (void)result;
    mode_args *a = args;
    if (a->on && !g_alt) {
        emit_str("\x1b[?1049h");
        g_alt = 1;
        ensure_restore_at_exit();
    } else if (!a->on && g_alt) {
        emit_str("\x1b[?1049l");
        g_alt = 0;
    }
}

/* Line wrap off. A full-screen redraw writes the bottom-right cell, and with
   wrap on that scrolls the screen by a line — which shifts the whole frame. */
static void nat_no_wrap(void *args, void *result) {
    (void)result;
    mode_args *a = args;
    if (a->on && !g_no_wrap) {
        emit_str("\x1b[?7l");
        g_no_wrap = 1;
        ensure_restore_at_exit();
    } else if (!a->on && g_no_wrap) {
        emit_str("\x1b[?7h");
        g_no_wrap = 0;
    }
}

static void nat_width(void *args, void *result) {
    (void)args;
    struct winsize ws;
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) != 0) { *(int32_t *)result = 0; return; }
    *(int32_t *)result = ws.ws_col;
}

static void nat_height(void *args, void *result) {
    (void)args;
    struct winsize ws;
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) != 0) { *(int32_t *)result = 0; return; }
    *(int32_t *)result = ws.ws_row;
}

/* 0-based: move_to(0, 0) is the top-left cell. */
static void nat_move_to(void *args, void *result) {
    (void)result;
    move_to_args *a = args;
    int x = a->x + 1;
    int y = a->y + 1;
    char buf[32];
    emit(buf, snprintf(buf, sizeof buf, "\x1b[%d;%dH", y, x));
}

static void nat_set_color(void *args, void *result) {
    (void)result;
    set_color_args *a = args;
    char buf[32];
    emit(buf, snprintf(buf, sizeof buf, "\x1b[%d;%dm", a->fg, a->bg));
}

#define TERMINAL_NATIVE(name) \
    static void locked_##name(void *args, void *result) { \
        pthread_mutex_lock(&terminal_mutex); \
        name(args, result); \
        pthread_mutex_unlock(&terminal_mutex); \
    }
TERMINAL_NATIVE(nat_raw_mode)
TERMINAL_NATIVE(nat_mouse_mode)
TERMINAL_NATIVE(nat_alt_screen)
TERMINAL_NATIVE(nat_no_wrap)
#undef TERMINAL_NATIVE

void terminal_register_natives(void) {
    native_add("term_raw_mode", locked_nat_raw_mode, "(int) -> void");
    native_add("term_mouse_mode", locked_nat_mouse_mode, "(int) -> void");
    native_add("term_alt_screen", locked_nat_alt_screen, "(int) -> void");
    native_add("term_no_wrap", locked_nat_no_wrap, "(int) -> void");
    native_add("term_restore", nat_restore, "() -> void");
    native_add("term_width", nat_width, "() -> int");
    native_add("term_height", nat_height, "() -> int");
    native_add("term_move_to", nat_move_to, "(int, int) -> void");
    native_add("term_set_color", nat_set_color, "(int, int) -> void");
}

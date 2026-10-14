#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include "compiler/diag.h"

void diag_init(Diagnostics *d) {
    d->file = NULL;
    d->source = NULL;
    d->error_count = 0;
    d->warning_count = 0;
    d->include_depth = 0;
    d->capturing = false;
    d->entries = NULL;
}

void diag_free(Diagnostics *d) {
    if (d->entries) {
        array_free(d->entries);
        d->entries = NULL;
    }
}

void diag_set_capture(Diagnostics *d, bool capturing) {
    d->capturing = capturing;
}

void diag_set_source(Diagnostics *d, const char *file, const char *source) {
    d->file = file;
    d->source = source;
}

void diag_push_include(Diagnostics *d, const char *file, int line) {
    if (d->include_depth < DIAG_MAX_INCLUDE) {
        d->includes[d->include_depth].file = file;
        d->includes[d->include_depth].line = line;
        d->include_depth++;
    }
}

void diag_pop_include(Diagnostics *d) {
    if (d->include_depth > 0) d->include_depth--;
}

/* 1-based column of `pos` within its line. */
static int compute_col(const char *source, const char *pos) {
    if (!source || !pos || pos < source) return 1;
    const char *line_start = pos;
    while (line_start > source && line_start[-1] != '\n') line_start--;
    return (int)(pos - line_start) + 1;
}

/* Locate the `line`-th line (1-based) in `source`. */
static void get_line(const char *source, int line, const char **out, size_t *len) {
    *out = NULL;
    *len = 0;
    if (!source || line < 1) return;
    const char *p = source;
    int cur = 1;
    while (cur < line && *p) {
        if (*p == '\n') cur++;
        p++;
    }
    if (cur != line) return;
    const char *s = p;
    while (*p && *p != '\n' && *p != '\r') p++;
    *out = s;
    *len = (size_t)(p - s);
}

/* The snippet under a diagnostic: the whole line when it is short, else a
   window around the caret with `...` where the line was cut. A generated
   file keeps everything on one line, and a kilobyte of source with a
   kilobyte of caret underline is unreadable. */
#define DIAG_SNIPPET_MAX 100   /* characters shown, at most */
#define DIAG_SNIPPET_LEAD 30   /* kept before the caret */
#define DIAG_TAB_STOP 8        /* a terminal's tab width */

/* The terminal column a byte of `line` starts at: a tab is one byte but a
   terminal advances it to the next stop, and the caret has to count what is
   printed, not what is stored. */
static size_t term_col(const char *line, size_t upto) {
    size_t col = 0;
    for (size_t i = 0; i < upto; i++)
        col += line[i] == '\t' ? DIAG_TAB_STOP - (col % DIAG_TAB_STOP) : 1;
    return col;
}

static void print_location(Diagnostics *d, int line, const char *pos, size_t len) {
    int col = compute_col(d->source, pos);

    const char *ls;
    size_t ll;
    get_line(d->source, line, &ls, &ll);
    if (!ls) return;

    int w = snprintf(NULL, 0, "%d", line);
    if (w < 1) w = 1;

    /* The window of the line to show, and where the caret sits in it. */
    size_t at = col > 0 ? (size_t)(col - 1) : 0;
    size_t start = 0, end = ll;
    if (ll > DIAG_SNIPPET_MAX) {
        start = at > DIAG_SNIPPET_LEAD ? at - DIAG_SNIPPET_LEAD : 0;
        if (start + DIAG_SNIPPET_MAX < ll) {
            end = start + DIAG_SNIPPET_MAX;
        } else {
            end = ll;
            start = end - DIAG_SNIPPET_MAX;
        }
    }
    const char *pre = start > 0 ? "..." : "";
    const char *post = end < ll ? "..." : "";

    /* The line, with tabs expanded the way the terminal shows them. */
    fprintf(stderr, " %*d | %s", w, line, pre);
    size_t printed = term_col(ls, start);
    for (size_t i = start; i < end; i++) {
        if (ls[i] == '\t') {
            size_t stop = DIAG_TAB_STOP - (printed % DIAG_TAB_STOP);
            for (size_t s = 0; s < stop; s++) fputc(' ', stderr);
            printed += stop;
        } else {
            fputc(ls[i], stderr);
            printed++;
        }
    }
    fprintf(stderr, "%s\n", post);

    /* Caret line: the token's span, clipped to the window; a token that runs
       past the cut ends in `...` too. */
    if (at > end) at = end;   /* a token past the visible line points at its end */
    size_t span = len ? len : 1;
    size_t caret = at + span > end ? end - at : span;
    if (caret == 0) caret = 1;
    bool continues = end < ll && at + span > end;

    size_t column = term_col(ls, at) - term_col(ls, start);
    size_t width = term_col(ls, at + caret) - term_col(ls, at);
    if (width == 0) width = 1;

    fprintf(stderr, " %*s | ", w, "");
    for (size_t i = 0; i < strlen(pre) + column; i++) fputc(' ', stderr);
    for (size_t i = 0; i < width; i++) fputc('^', stderr);
    if (continues) fputs("...", stderr);
    fprintf(stderr, "\n");
}

static void vreport(Diagnostics *d, int severity, const char *level, int line,
                    const char *pos, size_t len, const char *fmt, va_list ap) {
    int col = compute_col(d->source, pos);

    if (d->capturing) {
        if (!d->entries) d->entries = array_new(sizeof(DiagEntry));
        if (d->entries) {
            DiagEntry e;
            e.severity = severity;
            e.file = d->file;
            e.line = line;
            e.column = col;
            e.length = len;
            vsnprintf(e.message, sizeof(e.message), fmt, ap);
            array_push(d->entries, &e);
        }
        return;
    }

    const char *file = d->file ? d->file : "<input>";
    fprintf(stderr, "%s:%d:%d: %s: ", file, line, col, level);
    vfprintf(stderr, fmt, ap);
    fprintf(stderr, "\n");
    print_location(d, line, pos, len);
    /* Show how we got here: the chain of `use`s that led to this file. */
    for (int i = d->include_depth - 1; i >= 0; i--) {
        fprintf(stderr, "  note: imported from %s:%d\n",
                d->includes[i].file ? d->includes[i].file : "<input>",
                d->includes[i].line);
    }
}

void diag_error(Diagnostics *d, Token tok, const char *fmt, ...) {
    d->error_count++;
    va_list ap;
    va_start(ap, fmt);
    vreport(d, 1, "error", tok.line, tok.start, tok.length, fmt, ap);
    va_end(ap);
}

void diag_warning(Diagnostics *d, Token tok, const char *fmt, ...) {
    d->warning_count++;
    va_list ap;
    va_start(ap, fmt);
    vreport(d, 2, "warning", tok.line, tok.start, tok.length, fmt, ap);
    va_end(ap);
}

void diag_note(Diagnostics *d, const char *file, int line, const char *fmt, ...) {
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);

    if (d->capturing) {
        /* Fold it into the entry it follows, so structured consumers keep the
           context without a new severity level. */
        if (d->entries && array_length(d->entries) > 0) {
            DiagEntry *e = (DiagEntry *)array_back(d->entries);
            size_t used = strlen(e->message);
            snprintf(e->message + used, sizeof e->message - used,
                     " [note: %s at %s:%d]", buf, file ? file : "<input>", line);
        }
        return;
    }
    fprintf(stderr, "  note: %s (%s:%d)\n", buf, file ? file : "<input>", line);
}

void diag_summary(Diagnostics *d) {
    if (d->capturing) return;
    if (d->error_count == 0 && d->warning_count == 0) return;
    fprintf(stderr, "%d error%s, %d warning%s\n",
            d->error_count, d->error_count == 1 ? "" : "s",
            d->warning_count, d->warning_count == 1 ? "" : "s");
}

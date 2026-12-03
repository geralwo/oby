/*
 * The parser's recursion guard measures the stack it has — it does not count
 * levels against a constant. On a stack too small for the input's nesting it
 * reports `nested too deeply to parse` instead of running off the end of the
 * stack, whatever the machine's default stack size is and whatever a parser
 * change costs per level.
 *
 * The thread below gets 2 MB; 2000 levels need a few. The guard must fire,
 * and the process must survive it. Built and run by `./compile.sh test`.
 */

#include <pthread.h>
#include <stdio.h>
#include <string.h>

#include "compiler/lexer.h"
#include "compiler/parser.h"
#include "compiler/diag.h"
#include "core/arena.h"

#define DEPTH 2000
#define SMALL_STACK (2u * 1024 * 1024)

static char source[DEPTH * 2 + 16];
static int failures = 0;

static void *parse_deep(void *raw) {
    (void)raw;

    Diagnostics diag;
    diag_init(&diag);
    diag_set_source(&diag, "deep", source);
    diag_set_capture(&diag, true);

    Arena arena;
    arena_init(&arena);
    Lexer lex;
    lexer_init(&lex, source);
    Parser parser;
    parser_init(&parser, &lex, &arena, &diag);
    parse_program(&parser);

    if (diag.error_count == 0) {
        printf("FAIL: 2000 levels on a %u byte stack reported nothing\n",
               (unsigned)SMALL_STACK);
        failures++;
    } else {
        DiagEntry *e = (DiagEntry *)array_get(diag.entries, 0);
        if (!e || strcmp(e->message, "nested too deeply to parse") != 0) {
            printf("FAIL: expected the depth report, got '%s'\n",
                   e ? e->message : "?");
            failures++;
        }
    }

    arena_free(&arena);
    diag_free(&diag);
    return NULL;
}

int main(void) {
    size_t n = 0;
    memcpy(source + n, "deep := ", 7);
    n += 7;
    for (int i = 0; i < DEPTH; i++) source[n++] = '(';
    source[n++] = '1';
    for (int i = 0; i < DEPTH; i++) source[n++] = ')';
    source[n++] = '\n';
    source[n] = '\0';

    pthread_attr_t attr;
    if (pthread_attr_init(&attr) != 0) return 1;
    pthread_attr_setstacksize(&attr, SMALL_STACK);

    pthread_t thread;
    if (pthread_create(&thread, &attr, parse_deep, NULL) != 0) {
        printf("FAIL: cannot create a %u byte stack thread\n",
               (unsigned)SMALL_STACK);
        pthread_attr_destroy(&attr);
        return 1;
    }
    pthread_attr_destroy(&attr);
    pthread_join(thread, NULL);

    if (failures) {
        printf("%d failure(s)\n", failures);
        return 1;
    }
    printf("stack guard ok (2000 levels on a 2 MB stack)\n");
    return 0;
}

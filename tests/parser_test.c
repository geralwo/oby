#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "compiler/lexer.h"
#include "compiler/parser.h"
#include "compiler/diag.h"
#include "core/arena.h"
#include "util.h"

/* Parser-only corpus: the files under `tests/parse/`. One with no
expectations must parse cleanly; a malformed one declares the exact messages
it expects, in order, as `// error: <message>` lines. No sema, no VM — this
pins the parser's own contract (slice 1 of `plans/parser_ast_stabilization.md`). */

#define MAX_EXPECT 16
#define MAX_MSG 256

static int failures = 0;

static void check(int cond, const char *what) {
    if (!cond) {
        printf("FAIL: %s\n", what);
        failures++;
    }
}

/* Collect the `// error: ...` lines of `source`, in order. */
static size_t expected_errors(const char *source, char out[][MAX_MSG]) {
    size_t n = 0;
    const char *p = source;
    while (*p && n < MAX_EXPECT) {
        const char *line_end = strchr(p, '\n');
        size_t len = line_end ? (size_t)(line_end - p) : strlen(p);
        const char *line = p;
        while (len > 0 && (*line == ' ' || *line == '\t')) { line++; len--; }
        if (len >= 9 && memcmp(line, "// error:", 9) == 0) {
            line += 9;
            len -= 9;
            while (len > 0 && (*line == ' ' || *line == '\t')) { line++; len--; }
            while (len > 0 && (line[len - 1] == ' ' || line[len - 1] == '\t' ||
                               line[len - 1] == '\r')) len--;
            if (len >= MAX_MSG) len = MAX_MSG - 1;
            memcpy(out[n], line, len);
            out[n][len] = '\0';
            n++;
        }
        if (!line_end) break;
        p = line_end + 1;
    }
    return n;
}

static void run_case(const char *path) {
    char *source = read_file(path);
    if (!source) {
        printf("FAIL: cannot read %s\n", path);
        failures++;
        return;
    }

    char want[MAX_EXPECT][MAX_MSG];
    size_t want_n = expected_errors(source, want);

    Diagnostics diag;
    diag_init(&diag);
    diag_set_source(&diag, path, source);
    diag_set_capture(&diag, true);

    Arena arena;
    arena_init(&arena);
    Lexer lex;
    lexer_init(&lex, source);
    Parser parser;
    parser_init(&parser, &lex, &arena, &diag);
    ASTNode *program = parse_program(&parser);

    size_t got = 0;
    if (diag.entries) {
        for (size_t i = 0; i < array_length(diag.entries); i++) {
            DiagEntry *e = (DiagEntry *)array_get(diag.entries, i);
            if (!e || e->severity != 1) continue;
            if (got < want_n && strcmp(e->message, want[got]) == 0) {
                got++;
                continue;
            }
            if (got < want_n) {
                printf("FAIL %s: error %zu is \"%s\", expected \"%s\"\n",
                       path, got + 1, e->message, want[got]);
            } else {
                printf("FAIL %s: unexpected error \"%s\"\n", path, e->message);
            }
            failures++;
            got++;
        }
    }
    if (got < want_n) {
        printf("FAIL %s: %zu error(s) reported, %zu expected (missing \"%s\")\n",
               path, got, want_n, want[got]);
        failures++;
    }
    check(parser.had_error == (want_n > 0), path);

    /* A clean parse must be structurally sound: the grammar's required
       children present, lists well-formed, sema annotations still clear
       (`ast_validate` prints each violation it finds). */
    if (want_n == 0) check(ast_validate(program) == 0, path);

    diag_free(&diag);
    arena_free(&arena);
    free(source);
}

/* `ast_clone` handles every kind, by hand. A kind without a case trips the
   assert in its `default:` — so this loop turns a forgotten kind into a
   failing test here, not into a silently empty copy of the node. */
static void clone_every_kind(void) {
    Arena arena;
    arena_init(&arena);
    Token tok;
    memset(&tok, 0, sizeof tok);
    tok.kind = TOKEN_EOF;
    for (int k = 0; k < AST_KIND_COUNT; k++) {
        ASTNode *node = ast_node_new(&arena, (NodeType)k, tok);
        ASTNode *copy = ast_clone(&arena, node);
        char what[64];
        snprintf(what, sizeof what, "ast_clone covers node kind %d", k);
        check(copy != NULL && copy->kind == (NodeType)k, what);
    }
    arena_free(&arena);
}

int main(void) {
    static const char *cases[] = {
        "tests/parse/keyword_type.oby",
        "tests/parse/keyword_type_error.oby",
        "tests/parse/regex.oby",
        "tests/parse/regex_unterminated.oby",
        "tests/parse/ref_type.oby",
        "tests/parse/extern_block.oby",
        "tests/parse/missing_block.oby",
        "tests/parse/array_element_assign.oby",
        "tests/parse/block_recovery.oby",
        "tests/parse/table_recovery.oby",
        "tests/parse/array_length_overflow.oby",
        "tests/parse/type_ref_missing_name.oby",
        "tests/parse/tilde_continue.oby",
        /* Decision 1: `Type name` without `=` reports at once. */
        "tests/parse/bare_paths.oby",
        "tests/parse/array_type_no_default.oby",
        "tests/parse/member_pair.oby",
        /* Decision 2: member names are identifier-or-operator. */
        "tests/parse/member_name.oby",
        /* Decision 7: an empty type-argument list is not a list. */
        "tests/parse/empty_type_args.oby",
        /* Decision 6: `;` terminates like a newline. */
        "tests/parse/terminators.oby",
        /* A malformed number is one lexer error. */
        "tests/parse/malformed_number.oby",
        /* Slice 6, found by the fuzzer: a table body holds member forms, and
           a type-argument list cannot drop an argument. */
        "tests/parse/table_non_member.oby",
        "tests/parse/type_args_hole.oby",
        /* Slice 7: a parenthesized comparison is not a parameter list. */
        "tests/parse/paren_comparison.oby",
        /* The keyword form of a type alias (`type Name = <type>`). */
        "tests/parse/type_alias_general.oby",
        "tests/parse/type_alias_general_error.oby",
    };
    size_t n = sizeof cases / sizeof cases[0];
    for (size_t i = 0; i < n; i++) run_case(cases[i]);

    clone_every_kind();

    if (failures) {
        printf("%d failure(s)\n", failures);
        return 1;
    }
    printf("parser corpus ok (%zu cases)\n", n);
    return 0;
}

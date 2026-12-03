/*
 * The parser fuzzer. Random input must not crash the parser or hang it, and
 * anything it accepts without a diagnostic must be a tree the grammar
 * describes (`ast_validate`): a silent mis-parse is the failure this looks
 * for. Deterministic — the seed is a constant and a finding prints its
 * input — so a failure reproduces by rerunning the test.
 *
 * Three generators share one oracle: lexemes joined into plausible streams,
 * random bytes (the lexer's turn), and real sources with a few token edits
 * (the shapes the speculative trials actually miss). A finding is shrunk by
 * dropping tokens before it is reported.
 *
 * Built and run by `./compile.sh test`, which gives it 5 seconds — the hang
 * detector. With arguments, `parser_fuzz_test [seed] [cases]` explores.
 * Slice 6 of `plans/parser_ast_stabilization.md`.
 */

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "compiler/lexer.h"
#include "compiler/parser.h"
#include "compiler/diag.h"
#include "core/arena.h"
#include "util.h"

#define MAX_INPUT    512
#define MAX_SPANS   1024
#define MAX_UNIQUE    16
#define MAX_PRINTED    8
#define FUZZ_SEED 0x0B75EEDULL

static size_t findings = 0;      /* inputs the oracle rejected */
static size_t unique = 0;        /* distinct failures after shrinking */
static size_t printed = 0;
static char seen[MAX_UNIQUE][MAX_INPUT];
static uint64_t rng_state = FUZZ_SEED;
static char input[MAX_INPUT];

/* xorshift64: deterministic; the caller never seeds it with 0. */
static uint32_t rng(uint32_t n) {
    rng_state ^= rng_state << 13;
    rng_state ^= rng_state >> 7;
    rng_state ^= rng_state << 17;
    return (uint32_t)(rng_state % n);
}

/* ------------------------------------------------------------------ */
/* The oracle                                                         */
/* ------------------------------------------------------------------ */

/* Parse `text`; an error-free parse must produce a tree `ast_validate`
   accepts. Returns the number of violations (0 = fine). */
static size_t check_input(const char *text) {
    Diagnostics diag;
    diag_init(&diag);
    diag_set_source(&diag, "fuzz", text);
    diag_set_capture(&diag, true);

    Arena arena;
    arena_init(&arena);
    Lexer lex;
    lexer_init(&lex, text);
    Parser parser;
    parser_init(&parser, &lex, &arena, &diag);
    ASTNode *program = parse_program(&parser);

    size_t violations = 0;
    if (diag.error_count == 0) violations = ast_validate_quiet(program);

    arena_free(&arena);
    diag_free(&diag);
    return violations;
}

/* ------------------------------------------------------------------ */
/* Tokens: spans, and rebuilding text from them                       */
/* ------------------------------------------------------------------ */

typedef struct {
    const char *start;
    size_t len;
    TokenKind kind;
} Span;

typedef struct {
    size_t drop;          /* token to leave out, or SIZE_MAX */
    size_t dup;           /* token to write twice, or SIZE_MAX */
    size_t insert;        /* write `insert_text` before this token, or SIZE_MAX */
    const char *insert_text;
} Edits;

/* Every token of `text`, newline included. Returns the count. */
static size_t spans_of(const char *text, Span *out, size_t cap) {
    Lexer lex;
    lexer_init(&lex, text);
    size_t n = 0;
    while (n < cap) {
        Token t = scan_token(&lex);
        if (t.kind == TOKEN_EOF) break;
        out[n].start = t.start;
        out[n].len = t.length;
        out[n].kind = t.kind;
        n++;
    }
    return n;
}

typedef struct {
    char *dst;
    size_t cap, len;
} Out;

static void out_char(Out *o, char c) {
    if (o->len + 1 < o->cap) o->dst[o->len++] = c;
}

static void out_text(Out *o, const char *p, size_t n) {
    if (o->len + n + 1 > o->cap) n = o->cap > o->len + 1 ? o->cap - o->len - 1 : 0;
    memcpy(o->dst + o->len, p, n);
    o->len += n;
}

/* Rebuild text from tokens `spans[0..n)`, with `ed` applied (NULL = none).
   Tokens are separated by blanks and newline tokens are written as newlines,
   so the text lexes back into the same stream. The text stops when `cap`
   fills — a cut-off stream is a fine fuzz input. Returns false when nothing
   was written. */
static bool join_spans(char *dst, size_t cap, const Span *spans, size_t n,
                       const Edits *ed) {
    static const Edits none = { SIZE_MAX, SIZE_MAX, SIZE_MAX, NULL };
    if (!ed) ed = &none;
    Out o = { dst, cap, 0 };
    for (size_t i = 0; i < n; i++) {
        if (i == ed->insert && ed->insert_text) {
            if (o.len > 0 && dst[o.len - 1] != '\n') out_char(&o, ' ');
            out_text(&o, ed->insert_text, strlen(ed->insert_text));
        }
        if (i == ed->drop) continue;
        for (int twice = 0; twice < (i == ed->dup ? 2 : 1); twice++) {
            if (spans[i].kind == TOKEN_NEWLINE) { out_char(&o, '\n'); continue; }
            if (o.len > 0 && dst[o.len - 1] != '\n') out_char(&o, ' ');
            out_text(&o, spans[i].start, spans[i].len);
        }
    }
    dst[o.len] = '\0';
    return o.len > 0;
}

/* Drop tokens for as long as the violation survives, so a report shows a
   small input. */
static void shrink(char *text) {
    static Span spans[MAX_SPANS];
    static char trial[MAX_INPUT];
    size_t n = spans_of(text, spans, MAX_SPANS);
    for (bool again = true; again && n > 1; ) {
        again = false;
        for (size_t i = 0; i < n; i++) {
            Edits ed = { i, SIZE_MAX, SIZE_MAX, NULL };
            if (!join_spans(trial, sizeof trial, spans, n, &ed)) continue;
            if (strcmp(trial, text) == 0) continue;
            if (check_input(trial) == 0) continue;
            memcpy(text, trial, strlen(trial) + 1);
            n = spans_of(text, spans, MAX_SPANS);
            again = true;
            break;
        }
    }
}

/* Record a case whose parse was silent but whose tree broke the grammar. */
static void report(const char *generator, size_t case_no) {
    findings++;
    shrink(input);

    for (size_t i = 0; i < unique; i++)
        if (strcmp(seen[i], input) == 0) return;   /* same shape, one report */
    if (unique < MAX_UNIQUE) memcpy(seen[unique], input, strlen(input) + 1);
    unique++;
    if (printed >= MAX_PRINTED) return;
    printed++;

    printf("FAIL: %s (case %zu): parsed with no diagnostic, but the tree "
           "violates the grammar\n--- input (minimized) ---\n%s\n--- end ---\n",
           generator, case_no, input);
    fflush(stdout);

    /* Reparse with the printing validator, so the broken invariants show. */
    Diagnostics diag;
    diag_init(&diag);
    diag_set_source(&diag, "fuzz", input);
    diag_set_capture(&diag, true);
    Arena arena;
    arena_init(&arena);
    Lexer lex;
    lexer_init(&lex, input);
    Parser parser;
    parser_init(&parser, &lex, &arena, &diag);
    ASTNode *program = parse_program(&parser);
    ast_validate(program);
    arena_free(&arena);
    diag_free(&diag);
    printf("---\n");
    fflush(stdout);
}

static void try_input(const char *generator, size_t case_no) {
    if (check_input(input) > 0) report(generator, case_no);
}

/* ------------------------------------------------------------------ */
/* Generators                                                         */
/* ------------------------------------------------------------------ */

static const char *const lexemes[] = {
    /* statement words */
    "if", "else", "while", "for", "switch", "case", "default", "return",
    "break", "continue", "local", "type", "enum", "struct", "extern", "use",
    "and", "or", "not", "null", "borrow", "move", "readonly",
    /* names and literals */
    "x", "y", "f", "a", "T", "K", "Box", "List", "int", "String", "main",
    "0", "1", "42", "0xFF", "1_000", "1.5", "1f", "\"s\"", "\"${x}\"", "'a'",
    "_", "x_1",
    "/a/", "/\\d{2}/i", "/[/]/", "/=~/", "=~", "/(?:)/",
    /* punctuation and operators */
    "(", ")", "{", "}", "[", "]", ",", ".", "..", "...", "$", ":", "::", "->", "=",
    "==", "!=", "<", ">", "<=", ">=", "+", "-", "*", "/", "%", "+=", "-=",
    "*=", "/=", "%=", "&", "|", "^", "~", "<<", ">>", "&=", "|=", "^=",
    "<<=", ">>=", ";",
};
#define LEXEME_COUNT (sizeof lexemes / sizeof lexemes[0])

/* Plausible token streams: lexemes joined by blanks and newlines. */
static void gen_tokens(void) {
    size_t out = 0;
    size_t n = 2 + rng(28);
    for (size_t i = 0; i < n; i++) {
        if (rng(7) == 0) {
            if (out + 2 >= MAX_INPUT) break;
            input[out++] = '\n';
            continue;
        }
        const char *lex = lexemes[rng(LEXEME_COUNT)];
        size_t len = strlen(lex);
        size_t sep = (out > 0 && input[out - 1] != '\n') ? 1 : 0;
        if (out + sep + len + 1 >= MAX_INPUT) break;
        if (sep) input[out++] = ' ';
        memcpy(input + out, lex, len);
        out += len;
    }
    input[out] = '\0';
    if (out == 0) strcpy(input, "x");
}

/* Junk bytes: the lexer's turn at the oracle. */
static const char byte_alphabet[] =
    "(){}[]<>,.;:=$+-*/%!&|^~\\\"'`#@?_ \n\t"
    "abcxyzABCXYZ019";
#define BYTE_ALPHABET (sizeof byte_alphabet - 1)

static void gen_bytes(void) {
    size_t n = 1 + rng(140);
    for (size_t i = 0; i < n; i++) input[i] = byte_alphabet[rng(BYTE_ALPHABET)];
    input[n] = '\0';
}

/* A seed source, read and tokenized once: a mutation copies out of it, so it
   must stay alive for the whole run. */
static const char *const seed_paths[] = {
    "tests/parse/keyword_type.oby",
    "tests/parse/regex.oby",
    /* The parse corpus: near-miss shapes and exact diagnostics. */
    "tests/parse/array_element_assign.oby",
    "tests/parse/array_length_overflow.oby",
    "tests/parse/array_type_no_default.oby",
    "tests/parse/bare_paths.oby",
    "tests/parse/block_recovery.oby",
    "tests/parse/empty_type_args.oby",
    "tests/parse/malformed_number.oby",
    "tests/parse/member_name.oby",
    "tests/parse/member_pair.oby",
    "tests/parse/missing_block.oby",
    "tests/parse/table_recovery.oby",
    "tests/parse/terminators.oby",
    "tests/parse/tilde_continue.oby",
    "tests/parse/type_ref_missing_name.oby",
    /* Real programs: rich syntax for the trials to chew on. */
    "tests/parameter_pack_test.oby",
    "tests/generic_containers_test.oby",
    "tests/recursive_types_test.oby",
    "tests/cmp_overload_test.oby",
    "tests/switch_test.oby",
    "tests/type_alias_use_test.oby",
    "tests/inline_func_type_test.oby",
    "tests/member_default_test.oby",
    "tests/map_test.oby",
    "tests/string_kit_test.oby",
};
#define SEED_COUNT (sizeof seed_paths / sizeof seed_paths[0])

typedef struct {
    const char *path;
    char *src;
    Span *spans;
    size_t n;
} Seed;

static Seed seeds[SEED_COUNT];

static void load_seeds(void) {
    for (size_t i = 0; i < SEED_COUNT; i++) {
        seeds[i].path = seed_paths[i];
        seeds[i].src = read_file(seed_paths[i]);
        seeds[i].spans = (Span *)malloc(MAX_SPANS * sizeof(Span));
        seeds[i].n = (seeds[i].src && seeds[i].spans)
                         ? spans_of(seeds[i].src, seeds[i].spans, MAX_SPANS)
                         : 0;
    }
}

static void free_seeds(void) {
    for (size_t i = 0; i < SEED_COUNT; i++) {
        free(seeds[i].src);
        free(seeds[i].spans);
    }
}

/* A real source with a few token edits (drop, duplicate, insert a lexeme),
   read as a window so a long file still produces small cases. */
static bool gen_mutation(const Seed *seed) {
    if (seed->n == 0) return false;
    const Span *spans = seed->spans;
    size_t n = seed->n;

    size_t start = rng((uint32_t)n);
    Edits ed = { SIZE_MAX, SIZE_MAX, SIZE_MAX, NULL };
    size_t edits = 1 + rng(3);
    for (size_t e = 0; e < edits; e++) {
        size_t at = start + rng((uint32_t)(n - start));
        switch (rng(3)) {
            case 0: ed.drop = at; break;
            case 1: ed.dup = at; break;
            case 2:
                ed.insert = at;
                ed.insert_text = lexemes[rng(LEXEME_COUNT)];
                break;
        }
    }
    return join_spans(input, MAX_INPUT, spans + start, n - start, &ed);
}

int main(int argc, char **argv) {
    uint64_t seed = FUZZ_SEED;
    size_t cases = 10000;
    if (argc > 1) seed = strtoull(argv[1], NULL, 0);
    if (argc > 2) cases = (size_t)strtoul(argv[2], NULL, 0);
    rng_state = seed ? seed : FUZZ_SEED;
    load_seeds();

    for (size_t i = 0; i < cases; i++) {
        gen_tokens();
        try_input("lexeme stream", i);
    }
    for (size_t i = 0; i < cases; i++) {
        gen_bytes();
        try_input("random bytes", i);
    }
    for (size_t s = 0; s < SEED_COUNT; s++) {
        for (size_t i = 0; i < cases / 10; i++) {
            if (!gen_mutation(&seeds[s])) continue;
            try_input(seeds[s].path, i);
        }
    }
    free_seeds();

    if (findings) {
        printf("%zu finding(s), %zu distinct after shrinking%s\n", findings,
               unique, unique > MAX_PRINTED ? " (only the first are printed)" : "");
        return 1;
    }
    printf("parser fuzz ok (seed %#" PRIx64 ", streams %zu, bytes %zu, mutations %zu)\n",
           seed, cases, cases, SEED_COUNT * (cases / 10));
    return 0;
}

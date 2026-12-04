/*
 * The round trip: a source that parses cleanly, its tree written back out as
 * OBY (`ast_emit`), and that text parsed again must give the same tree
 * (`ast_dump`). Sources whose parse reports errors are skipped — their trees
 * are partial on purpose, and `tests/parser_test.c` owns them.
 *
 * The same walk records which node kinds the sources reach; a kind that no
 * listed source produces fails the test, so "the corpus covers every
 * production" is checked, not claimed (a kind is one syntactic form since
 * slice 5). When one is reported missing, add the snippet to
 * `tests/parse/productions.oby`.
 *
 * Built and run by `./compile.sh test`. Slice 7 of
 * `plans/parser_ast_stabilization.md` (Phase 5, second half, Phase 6).
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "compiler/lexer.h"
#include "compiler/parser.h"
#include "compiler/diag.h"
#include "compiler/ast_emit.h"
#include "core/arena.h"
#include "util.h"

static int failures = 0;
static size_t round_tripped = 0;
static size_t skipped = 0;
static bool seen[AST_KIND_COUNT];

/* Mark every kind in the subtree (for the coverage check). */
static void mark_children(ASTNode *node, void *ctx) {
    (void)ctx;
    if (!node) return;
    seen[node->kind] = true;
    ast_for_each_child(node, NULL, mark_children);
}

static void mark_kinds(ASTNode *program) {
    mark_children(program, NULL);
}

/* Parse `text`; `*errors` receives the diagnostic count. */
static ASTNode *parse_text(const char *label, const char *text, Arena *arena,
                           int *errors) {
    Diagnostics diag;
    diag_init(&diag);
    diag_set_source(&diag, label, text);
    diag_set_capture(&diag, true);

    Lexer lex;
    lexer_init(&lex, text);
    Parser parser;
    parser_init(&parser, &lex, arena, &diag);
    ASTNode *program = parse_program(&parser);

    *errors = diag.error_count;
    diag_free(&diag);
    return program;
}

/* A parse that fails on written source is a printer bug; show the parser's
   own message for each diagnostic. */
static void report_errors(const char *text) {
    Diagnostics diag;
    diag_init(&diag);
    diag_set_source(&diag, "<emitted>", text);
    diag_set_capture(&diag, true);

    Arena arena;
    arena_init(&arena);
    Lexer lex;
    lexer_init(&lex, text);
    Parser parser;
    parser_init(&parser, &lex, &arena, &diag);
    parse_program(&parser);

    for (size_t i = 0; i < array_length(diag.entries); i++) {
        DiagEntry *e = (DiagEntry *)array_get(diag.entries, i);
        if (e && e->severity == 1) printf("  %d:%d: %s\n", e->line, e->column, e->message);
    }

    arena_free(&arena);
    diag_free(&diag);
}

static void run_case(const char *path) {
    char *src = read_file(path);
    if (!src) {
        printf("FAIL: cannot read %s\n", path);
        failures++;
        return;
    }

    Arena arena;
    arena_init(&arena);

    int errors = 0;
    ASTNode *program = parse_text(path, src, &arena, &errors);
    if (errors > 0) {   /* an error source: not this test's subject */
        skipped++;
        arena_free(&arena);
        free(src);
        return;
    }
    mark_kinds(program);

    /* Round one: the tree as parsed, its dump and its source. */
    char *dump1 = ast_dump(&arena, program);
    char *text1 = ast_emit(&arena, program);

    /* Round two: the written source, parsed again. */
    int errors2 = 0;
    ASTNode *again = parse_text("<emitted>", text1, &arena, &errors2);
    if (errors2 > 0) {
        printf("FAIL: %s: the written source does not parse:\n", path);
        report_errors(text1);
        printf("---\n%s---\n", text1);
        failures++;
        arena_free(&arena);
        free(src);
        return;
    }
    mark_kinds(again);
    char *dump2 = ast_dump(&arena, again);
    char *text2 = ast_emit(&arena, again);

    if (strcmp(dump1, dump2) != 0) {
        printf("FAIL: %s: the tree changed through the round trip\n"
               "--- parsed ---\n%s\n--- reparsed ---\n%s\n", path, dump1, dump2);
        failures++;
    }
    if (strcmp(text1, text2) != 0) {
        printf("FAIL: %s: writing is not stable\n--- first ---\n%s"
               "--- second ---\n%s", path, text1, text2);
        failures++;
    }
    round_tripped++;

    arena_free(&arena);
    free(src);
}

static const char *const sources[] = {
    "tests/bool_test.oby",
    "tests/c_callback_test.oby",
    "tests/int8_test.oby",
    "tests/uint16_test.oby",
    "tests/parameter_pack_test.oby",
    "tests/struct_initializer_test.oby",
    "tests/inheritance_test.oby",
    "tests/inheritance_generic_test.oby",
    "tests/inheritance_advanced_test.oby",
    /* The parse corpus: one shape per case, error cases included (skipped). */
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
    "tests/parse/paren_comparison.oby",
    "tests/parse/table_non_member.oby",
    "tests/parse/type_alias_general.oby",
    "tests/parse/table_recovery.oby",
    "tests/parse/terminators.oby",
    "tests/parse/tilde_continue.oby",
    "tests/parse/type_args_hole.oby",
    "tests/parse/type_ref_missing_name.oby",
    /* The prelude: the richest real OBY code there is. */
    "src/prelude/core.oby",
    "src/prelude/io.oby",
    "src/prelude/List.oby",
    "src/prelude/Map.oby",
    "src/prelude/Set.oby",
    "src/prelude/Pair.oby",
    "src/prelude/String.oby",
    "src/prelude/vec.oby",
    "src/prelude/math.oby",
    "src/prelude/Json.oby",
    "src/prelude/Regex.oby",
    "tests/parse/regex.oby",
    "tests/parse/keyword_type.oby",
    "tests/keyword_type_test.oby",
    "tests/regex_test.oby",
    "src/prelude/File.oby",
    "src/prelude/Time.oby",
    "src/prelude/Socket.oby",
    "src/prelude/Terminal.oby",
    /* Tests: syntax the prelude does not use. */
    "tests/parser_coverage_test.oby",
    "tests/packed_test.oby",
    "tests/packed_nested_test.oby",
    "tests/closure_test.oby",
    "tests/interp_string_test.oby",
    "tests/char_test.oby",
    "tests/byte_classification_test.oby",
    "tests/operator_member_test.oby",
    "tests/index_overload_test.oby",
    "tests/syntax_revision_test.oby",
    "tests/parse/index_operator.oby",
    "tests/cmp_overload_test.oby",
    "tests/type_alias_test.oby",
    "tests/type_alias_use_test.oby",
    "tests/inline_func_type_test.oby",
    "tests/func_type_test.oby",
    "tests/switch_test.oby",
    "tests/for_empty_header_test.oby",
    "tests/semicolon_separator_test.oby",
    "tests/dollar_test.oby",
    "tests/underscore_ident_test.oby",
    "tests/repeat_test.oby",
    "tests/array_test.oby",
    "tests/array_literal_coerce_test.oby",
    "tests/generic_test.oby",
    "tests/generic_containers_test.oby",
    "tests/generic_method_test.oby",
    "tests/generic_func_test.oby",
    "tests/member_default_test.oby",
    "tests/param_default_test.oby",
    "tests/conditional_test.oby",
    "tests/owned_local_test.oby",
    "tests/member_type_test.oby",
    "tests/null_test.oby",
    "tests/logic_test.oby",
    "tests/control_test.oby",
    "tests/method_instance_test.oby",
    "tests/recursive_types_test.oby",
    "tests/string_kit_test.oby",
    "tests/map_test.oby",
    "tests/list_test.oby",
    "tests/set_test.oby",
    "tests/vec_test.oby",
    "tests/json_test.oby",
    "tests/alias_return_test.oby",
    "tests/parse/ref_type.oby",
    "tests/parse/extern_block.oby",
    "tests/mixed_packed_test.oby",
    "tests/private_member_test.oby",
    "tests/implicit_self_test.oby",
    "tests/private_contextual_test.oby",
    "tests/unified_reference_test.oby",
};
#define SOURCE_COUNT (sizeof sources / sizeof sources[0])

int main(void) {
    for (size_t i = 0; i < SOURCE_COUNT; i++) run_case(sources[i]);

    /* Phase 6: the sources above must reach every kind the grammar has. */
    size_t missing = 0;
    for (int k = 0; k < AST_KIND_COUNT; k++) {
        if (!seen[k]) {
            printf("FAIL: no source produces %s\n", ast_kind_name((NodeType)k));
            missing++;
        }
    }
    if (missing) {
        printf("%zu kind(s) uncovered; add a snippet to tests/parse/productions.oby\n",
               missing);
    }

    if (failures || missing) {
        printf("%d failure(s)\n", failures);
        return 1;
    }
    printf("round trip ok (%zu sources, %zu error sources skipped)\n",
           round_tripped, skipped);
    return 0;
}

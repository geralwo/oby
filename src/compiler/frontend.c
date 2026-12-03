#include <assert.h>
#include <stdlib.h>
#include <string.h>

#include "compiler/frontend.h"
#include "compiler/lexer.h"
#include "compiler/parser.h"

void frontend_init(Frontend *fe) {
    memset(fe, 0, sizeof *fe);
    diag_init(&fe->diag);
}

bool frontend_parse(Frontend *fe, const char *label, char *source) {
    assert(fe->source == NULL);

    fe->source = source;
    diag_set_source(&fe->diag, label, source);
    arena_init(&fe->arena);

    Lexer lexer;
    lexer_init(&lexer, source);
    Parser parser;
    parser_init(&parser, &lexer, &fe->arena, &fe->diag);
    fe->program = parse_program(&parser);

    return !parser.had_error;
}

bool frontend_check(Frontend *fe, const char *label) {
    sema_init(&fe->sema, &fe->arena, &fe->diag);
    fe->sema.natives = fe->natives;
    fe->sema.read_source = fe->read_source;
    fe->sema.read_ctx = fe->read_ctx;
    sema_check(&fe->sema, fe->program, label);
    return fe->diag.error_count == 0;
}

bool frontend_run(Frontend *fe, const char *label, char *source) {
    if (!frontend_parse(fe, label, source)) return false;
    return frontend_check(fe, label);
}

void frontend_free(Frontend *fe) {
    NativeCatalog natives = fe->natives;
    arena_free(&fe->arena);
    diag_free(&fe->diag);
    free(fe->source);
    frontend_init(fe);
    fe->natives = natives;
}

#ifndef OBY_PARSER_H
#define OBY_PARSER_H

#include "compiler/lexer.h"
#include "compiler/ast.h"
#include "compiler/diag.h"
#include "core/arena.h"

typedef struct {
    Lexer *lexer;
    Token current;
    Token previous;
    bool had_error;
    bool quiet;      /* speculative parse: suppress diagnostics */
    Arena *arena;
    Diagnostics *diag;
    int  type_arg_depth;   /* >0 while parsing a `Name<...>` argument list */
    bool pending_gt;       /* a consumed `>>` still owes a `>` to an enclosing list */
    bool in_table_stmt;    /* the next parse_stmt is a table field */
    Token near_miss_tok;   /* where a recorded near miss would be reported */
    const char *near_miss_msg;   /* NULL = none */
    Array *deferred;       /* reports a speculative parse suppressed (Array of
                              DeferredReport): flushed on commit, truncated on
                              a rewind */
} Parser;

void parser_init(Parser *p, Lexer *lexer, Arena *arena, Diagnostics *diag);
ASTNode *parse_program(Parser *p);

#endif // OBY_PARSER_H
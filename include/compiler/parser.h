#ifndef OBY_PARSER_H
#define OBY_PARSER_H

#include "compiler/lexer.h"
#include "compiler/ast.h"
#include "compiler/diag.h"
#include "core/arena.h"

/* A `(` seen by a lookahead scan, with the kind of the token that followed
   its matching `)`. The parser keeps a direct-mapped table of these: a hit
   is only taken on an exact key match, so a stale entry is a miss, never a
   wrong answer, and a scan answers every `(` it passes. */
typedef struct {
    const char *at;
    TokenKind after;
} ParenMatch;

#define PAREN_CACHE 256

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
    int nest_depth;        /* recursion guard: see `enter_nested` */
    const char *stack_floor;   /* where the guard reports: the thread's floor,
                                  or NULL when the platform does not say */
    bool depth_exceeded;   /* the guard fired: report nothing more on this
                              statement (the cascade after a depth error is
                              noise, one report per nesting level) */
    Array *deferred;       /* reports a speculative parse suppressed (Array of
                              DeferredReport): flushed on commit, truncated on
                              a rewind */
    Array *scan_stack;     /* open `(` of the lookahead scan in progress */
    ParenMatch *paren_cache;   /* answers of past scans (`((((1))))` stays linear) */
} Parser;

void parser_init(Parser *p, Lexer *lexer, Arena *arena, Diagnostics *diag);
ASTNode *parse_program(Parser *p);

#endif // OBY_PARSER_H
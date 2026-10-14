#ifndef OBY_AST_EMIT_H
#define OBY_AST_EMIT_H

#include "compiler/ast.h"
#include "core/arena.h"

/* Write `program` back out as OBY source. The result is allocated in `arena`
   and NUL-terminated. The form is conservative on purpose: every expression
   whose shape could re-bind differently gets parentheses, statements get one
   line each, and only syntax is read (no sema annotations) — so parsing the
   result gives the same tree back. `tests/roundtrip_test.c` is the contract;
   it is not a formatter (`plans/backlog.md`, "Formatting"). */
char *ast_emit(Arena *arena, const ASTNode *program);

/* A canonical, complete text dump of a freshly parsed tree: one compact
   s-expression, every syntax field named, no positions and no sema
   annotations. Two trees are equal exactly when their dumps are, so the
   round-trip test compares dumps (and so catches a field `ast_emit` fails to
   write). */
char *ast_dump(Arena *arena, const ASTNode *node);

#endif // OBY_AST_EMIT_H

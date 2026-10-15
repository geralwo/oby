#ifndef OBY_AST_PRINTER_H
#define OBY_AST_PRINTER_H

#include "compiler/ast.h"

void print_ast(ASTNode *node, int depth);

/* Print every loaded unit's tree — the prelude, its imports and the script —
   each under a header naming its file. `units` is an Array of ProgramUnit* in
   dependency order (a file follows everything it `use`s). */
void print_ast_units(Array *units);

#endif // OBY_AST_PRINTER_H
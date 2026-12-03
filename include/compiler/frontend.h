#ifndef OBY_FRONTEND_H
#define OBY_FRONTEND_H

#include <stdbool.h>

#include "compiler/ast.h"
#include "compiler/diag.h"
#include "compiler/sema.h"
#include "core/arena.h"

/* One compilation in progress: the frontend's arena, diagnostics, and the
   checked program. The arena owns the compilation's memory — the AST, the
   scopes and types, and the heap blocks that cannot bump-allocate (array
   buffers, imported sources); `frontend_free` releases it all. */
typedef struct {
    NativeCatalog natives; /* caller-owned declarations, required by extern */
    Diagnostics diag;
    Arena       arena;
    Sema        sema;
    ASTNode    *program;
    char       *source;  /* owned */
    /* An optional source provider for `use` — the language server's open
       documents, so an import is read as it is being edited. NULL reads the
       embedded table and the disk. */
    SourceReadFn read_source;
    void        *read_ctx;
} Frontend;

/* A zeroed frontend, ready for `frontend_run`. */
void frontend_init(Frontend *fe);

/* Parse `source` into `fe->program`, which is named `label` in diagnostics and
   is the base `use` resolves against. Takes ownership of `source`. Returns
   false when the parse reported an error. */
bool frontend_parse(Frontend *fe, const char *label, char *source);

/* Check the program `frontend_parse` built (sema attaches its annotations and
   may rewrite nodes). Returns false when any diagnostic was an error. */
bool frontend_check(Frontend *fe, const char *label);

/* Parse and typecheck `source`, which is named `label` in diagnostics and is
   the base `use` resolves against. Takes ownership of `source`. Returns false
   when any diagnostic was an error. Call `frontend_free` before running a
   frontend again. */
bool frontend_run(Frontend *fe, const char *label, char *source);

/* Release compilation state; retain the caller-supplied native catalog for reuse. */
void frontend_free(Frontend *fe);

#endif // OBY_FRONTEND_H

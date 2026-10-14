#ifndef OBY_STACK_H
#define OBY_STACK_H

#include <stdbool.h>
#include <stddef.h>

/* Run `job(ctx)` on a thread whose stack is sized from a source of
   `source_len` bytes: the parser, the checker and codegen all recurse with
   the input's nesting, so the room they get grows with the room the input
   could possibly need instead of being a hand-picked depth limit. The
   reservation is address space; its pages are committed only as the job
   touches them.

   Returns false, running nothing, when no such thread could be started — the
   caller then runs the job on its own stack, where the parser's own guard
   keeps a deep input from crashing the compiler. */
bool stack_run(size_t source_len, void (*job)(void *), void *ctx);

#endif // OBY_STACK_H

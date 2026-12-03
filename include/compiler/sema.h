#ifndef OBY_SEMA_H
#define OBY_SEMA_H

#include "compiler/ast.h"
#include "interface/native.h"
#include "compiler/type.h"
#include "compiler/diag.h"
#include "core/arena.h"

/* A source provider for `use`: the language server's open documents, so an
   import is read as it is being edited. Returns the text of `path` (borrowed
   from the context), or NULL when the path is unknown — the embedded table
   and the disk are then consulted. */
typedef const char *(*SourceReadFn)(void *ctx, const char *path);

/* A parsed source file plus the info needed to report errors in it. */
typedef struct {
    ASTNode *program;
    const char *file;
    const char *source;
    bool is_prelude;
    /* The number of global symbols when this unit's types finished
       registering: the types this file (and its imports) can see. Files
       loaded later — the script after the prelude — sit past this point, so
       they are not part of this unit's view (`lookup_type_name_own_unit`). */
    size_t type_count;
} ProgramUnit;

/* The semantic analysis (typecheck) pass.
 *
 * It resolves `use` imports (pragma-once), registers type and function
 * definitions, then walks every body to resolve paths and annotate each
 * AST node with its `Type`. Errors are reported to stderr and recorded in
 * `had_error`. */
typedef struct {
    Arena *arena;
    TypeContext types;
    Scope *global;
    Scope *current;         /* scope stack top while checking */
    Type *current_ret;      /* return type of the enclosing function */
    bool had_error;
    uint64_t concurrency_epoch;
    bool concurrency_valid;
    unsigned concurrency_parameter_depth;
    Diagnostics *diag;
    Array *programs;        /* Array of ProgramUnit* (incl. imports) */
    bool loading_prelude;
    Array *loaded;          /* Array of char* (resolved import paths) */
    const char *main_dir;   /* directory of the entry file */
    size_t global_size;     /* bytes of global storage assigned */
    int func_depth;         /* >0 while checking a function body */
    Scope *ownership_scope; /* innermost lexical block, excluding for headers */
    int loop_depth;         /* >0 while checking a loop body */
    int cur_func;           /* nesting id of the function body being checked (0 = top level) */
    int func_seq;           /* source of `cur_func` ids */
    Array *func_stack;      /* Array of ASTNode* (function literals being checked, innermost last) */
    int in_default;         /* >0 while checking an instance member's initializer */
    Symbol *default_member;  /* the member whose initializer is being checked, or NULL */
    int in_callee;          /* >0 while resolving a call's callee: not a value read */
    int in_receiver;        /* >0 while resolving a call's receiver: a tracked
                               borrow, verified once the method is picked */
    Scope *field_enclosing; /* scope around a `{}` literal whose members shadow it */
    Type *access_owner;    /* lexical type granting private access */
    Type *cur_owner;        /* type whose member function body is being checked */
    Symbol *cur_receiver;   /* that method's receiver parameter, or NULL */
    int inst_depth;         /* >0 while checking an instantiated generic body */
    Array *inst_frames;     /* Array of InstFrame: bodies being checked, innermost last */
    bool defer_inst;        /* while registering: instances queue for checking */
    Array *pending_insts;   /* Array of Type* whose body has not been checked */
    NativeCatalog natives; /* supplied declarations, no native implementations */
    Array *source_natives; /* SourceNative: checked C declarations, data only */
    Type *extern_namespace; /* current named C block, or NULL for global declarations */
    SourceReadFn read_source; /* optional `use` lookup (NULL: embedded + disk) */
    void *read_ctx;         /* its context */
} Sema;

typedef struct {
    ASTNode *declaration;
    const char *file;
    const char *library;
    const char *id;
} SourceNative;

void sema_init(Sema *s, Arena *arena, Diagnostics *diag);
/* `path` is the entry file path; used to resolve relative `use` imports. */
void sema_check(Sema *s, ASTNode *program, const char *path);

#endif // OBY_SEMA_H

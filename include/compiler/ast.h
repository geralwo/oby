#ifndef OBY_AST_H
#define OBY_AST_H

#include "compiler/lexer.h"
#include "compiler/type.h"
#include "core/array.h"
#include "core/arena.h"

/* One segment of a path. `is_static` is true for `::` (type/static access)
   and false for `.` (instance access). `type_args` is a `Name<...>` argument
   list — an Array of type references, or NULL when the segment names no
   arguments; see `plans/done/generics.md`. */
typedef struct {
    char *name;             /* always set */
    bool is_static;
    Array *type_args;       /* ASTNode* type refs, or NULL */
    Token tok;              /* the identifier, for tooling (hover, definition) */
} PathSegment;

/* One constant of an enum definition. */
typedef struct {
    const char *name;       /* always set */
    struct ASTNode *value;  /* explicit value expression, or NULL */
    long auto_value;        /* SEMA: resolved value when `value` is NULL */
    Token tok;              /* the constant's name token, for tooling */
} EnumItem;

typedef enum {
    AST_PROGRAM,
    AST_PACKED_DEF,
    AST_TYPE_DEF,
    AST_TYPE_ALIAS,
    AST_ENUM_DEF,
    AST_ARRAY_TYPE,
    AST_FUNC_TYPE,
    AST_BIND,
    AST_ASSIGN,
    AST_COMPOUND_ASSIGN,
    AST_MEMBER_ASSIGN,
    AST_MEMBER_ACCESS,
    AST_CALL,
    AST_INDEX,
    AST_TABLE_LITERAL,
    AST_ARRAY_LITERAL,
    AST_INTERPOLATED_STRING,
    AST_BINARY_EXPR,
    AST_UNARY_EXPR,
    AST_CONDITIONAL_EXPR,
    AST_NUMBER_LITERAL,   /* NUMBER and FLOAT tokens; `token.kind` says which */
    AST_STRING_LITERAL,
    AST_CHAR_LITERAL,
    AST_PATH,
    AST_RETURN,
    AST_BREAK,
    AST_CONTINUE,
    AST_IF,
    AST_WHILE,
    AST_FOR,
    AST_SWITCH,
    AST_CASE,
    AST_NULL,
    AST_USE,
    AST_FUNC_LITERAL,
    AST_EXTERN_DEF,
    AST_EXTERN_BLOCK,
    AST_PARAM,
    AST_BLOCK,
    AST_PACK_EXPANSION, /* postfix ...; operand in as.unary, compile-time only */
    /* Not a kind: the count. A new kind goes above this line; the checklist
       that keeps the AST coherent depends on it — `ast_clone` aborts on an
       unhandled kind and `tests/parser_test.c` clones one node of every kind
       up to here, while `ast_validate` must add a `case` for it. */
    AST_KIND_COUNT
} NodeType;

/* Compiler intrinsics recognized from method-style syntax; they are not real
   function calls. */
typedef enum {
    BUILTIN_NONE = 0,
    BUILTIN_ARRAY_PUSH,
    BUILTIN_ARRAY_POP,
    BUILTIN_ARRAY_INSERT,
    BUILTIN_ARRAY_REMOVE,
    BUILTIN_ARRAY_SWAP,
    BUILTIN_FREE,
    BUILTIN_MALLOC_STRING,
    BUILTIN_REFERENCE,
    BUILTIN_THREAD_SPAWN,
    BUILTIN_THREAD_JOIN,
    BUILTIN_THREAD_JOIN_RESULT,
    BUILTIN_THREAD_OUTCOME_OK,
    BUILTIN_THREAD_OUTCOME_ERROR,
    BUILTIN_THREAD_OUTCOME_TRACE,
    BUILTIN_THREAD_OUTCOME_VALUE,
    BUILTIN_SHARED_NEW,
    BUILTIN_SHARED_CLONE,
    BUILTIN_SHARED_WITH_LOCK,
    BUILTIN_SHARED_WITH_LOCKS,
    BUILTIN_ATOMIC_NEW,
    BUILTIN_ATOMIC_CLONE,
    BUILTIN_ATOMIC_LOAD,
    BUILTIN_ATOMIC_STORE,
    BUILTIN_ATOMIC_EXCHANGE,
    BUILTIN_ATOMIC_COMPARE_EXCHANGE,
    BUILTIN_ATOMIC_FETCH_ADD,
    BUILTIN_ATOMIC_FETCH_SUB,
    BUILTIN_CANCELLATION_SOURCE,
    BUILTIN_CANCELLATION_CLONE,
    BUILTIN_CANCELLATION_TOKEN,
    BUILTIN_CANCELLATION_REQUEST,
    BUILTIN_CANCELLATION_QUERY,
    BUILTIN_CHANNEL_NEW,
    BUILTIN_CHANNEL_CLONE,
    BUILTIN_CHANNEL_CLOSE,
    BUILTIN_CHANNEL_SEND,
    BUILTIN_CHANNEL_TRY_SEND,
    BUILTIN_CHANNEL_RECEIVE,
    BUILTIN_CHANNEL_TRY_RECEIVE,
    BUILTIN_CHANNEL_STATUS,
    BUILTIN_CHANNEL_VALUE,
    BUILTIN_CHANNEL_UNSENT,
} BuiltinId;

/* What sema learned about a node, kept apart from the syntax: a freshly
   parsed tree has every field clear (`ast_validate` checks that), and
   `ast_clone` copies syntax only. */
typedef struct {
    Type *access_owner; /* lexical privacy context for editor queries */
    uint32_t concurrency_effects; /* concrete function: transitive capabilities */
    uint32_t concurrency_body_effects, concurrency_capture_effects;
    bool concurrency_calls_native;
    bool concurrency_checked;
    struct ASTNode *concurrency_origin; /* first transitive capability witness */
    uint32_t concurrency_origin_effects;
    uint64_t concurrency_epoch; /* per-Sema collection, avoiding repeated AST/instance walks */
    uint64_t thread_epoch;
    uint64_t concurrency_parameter_epoch;
    uint32_t *concurrency_parameters; /* arena-owned, per concrete parameter */
    uint32_t *concurrency_scoped_parameters; /* includes unrelated reference use */
    uint64_t concurrency_borrow_epoch;
    uint32_t concurrency_borrow_group; /* all protected parameters together */
    bool resource_entry; /* private prelude primitive, not a checked public call */
    bool resource_call_target;
    Symbol *implicit_receiver; /* function literal: lexical receiver for completion */
    struct ASTNode *reference_compound_source;
    bool reference_store; /* assignment writes once through a reference */
    unsigned ownership_kind; /* 0 inline, 1 reference, 2 owned, 3 manual, 4 shared */
    bool transfers;
    bool manual_alloc;
    bool produces_owner;
    bool policy_constant;
    /* AST_INDEX: a constant index into a packed type, folded at check time. */
    long const_index;
    bool has_const_index;
    /* AST_CALL: the intrinsic a method-style call resolves to. */
    int builtin;
    /* AST_PATH: one resolved symbol per part. */
    Array *syms;
    /* AST_FUNC_LITERAL: captures, nesting id, generic instantiation. */
    Array *upvalues;
    int func_id;
    Array *type_args;
    Array *insts;
    const char *pack_name; /* specialized function: source value-pack name */
    Array *pack_params;    /* specialized function: expanded AST_PARAM nodes */
    /* AST_EXTERN_DEF: the native the declaration binds to. */
    int native_id;
    /* AST_ARRAY_LITERAL: the folded repeat count. */
    size_t count;
    bool count_const;
    /* AST_PATH / AST_MEMBER_ACCESS: the node is a *bound method value* — a
       method read from a receiver, which remembers it. Codegen emits a closure
       over the receiver instead of loading the function value. */
    bool bound_method;
    bool super_call; /* call the lexical base implementation directly */
    bool construction_receiver;
    Array *method_type_args;
    bool is_method;  /* function/extern: implicit `self` parameter was injected */
    /* AST_PARAM: defaults resolve where the signature was declared. */
    Scope *default_scope;
    const char *default_file;
    bool default_checked;
    bool owned_read; /* a reference read by interpolation or a local alias */
    bool return_transfer; /* AST_RETURN: transfer the owner if it is scoped */
    bool borrowed_result; /* AST_RETURN: leave ownership with the lender */
    bool generic_object_literal;
    Symbol *free_owner; /* direct checked object::free */
    bool infer_return_captures; /* directly returned closure can take scoped owners */
    bool callback_borrows_checked; /* AST_PARAM: verified as borrowed */
    Symbol *mutated_slots; /* owning root whose fields or elements may change */
    Symbol *mutated_field; /* known field within the mutated root, if any */
    Symbol *exclusive_borrow; /* alias through which a checked write takes place */
    Symbol *extracted_from; /* AST_CALL: the root supplying an extracted element */
    Symbol *owned_array_field; /* an array reached through an owning instance field */
    Symbol *receiver_write_field; /* a method may change the elements of this field */
    bool receiver_writes_slots;
    Symbol *receiver_result_field; /* a method returns a borrow of one of its elements */
    Symbol *borrowed_array_field; /* a call returned an element borrow */
    Symbol *borrowed_receiver; /* binding that keeps a returned element alive */
    Array *slot_loans; /* StoragePath*: borrowed array slots, or parameter loans on a function */
    Array *slot_writes; /* StoragePath*: invalidated array slots, or parameter effects on a function */
    Symbol *move_source; /* explicit move expression whose storage is consumed */
} SemaInfo;

/* The syntax tree. `docs/grammar.md` is the syntax it encodes; a tree a
   successful parse produced is fully described by that grammar.

   Every node starts zeroed (`ast_node_new`), and the parser writes only
   syntax. What sema learns while checking lives in `type`, `sym` and `sema`:
   all three are clear in a freshly parsed tree (`ast_validate` reports a
   fresh tree that already carries one), and clone does not carry them over.

   A node is read in one of two ways. If a field is "required", the parser
   guarantees it after an error-free parse; "optional" fields are NULL when
   the grammar part they hold is absent. Array fields are always allocated,
   though they may be empty — except the ones noted as NULL, whose absence is
   itself meaningful — and their elements are never NULL. */
typedef struct ASTNode {
    NodeType kind;      /* which union member is live */
    Type *type;         /* SEMA: the node's resolved type; NULL until checked */
    Symbol *sym;        /* SEMA: the node's resolved symbol (a switch case
                           stores the `::==` member it compares with) */
    SemaInfo sema;      /* SEMA: the rest of what checking learned */
    bool is_private;   /* SYNTAX: contextual private declaration modifier */
    bool is_override;  /* SYNTAX: replacement of an inherited method */
    bool has_type_pack; /* SYNTAX: last generic parameter is a type pack */
    Token token;        /* the anchor token, for diagnostics and tooling */

    union {
        /* `left op right`; both sides required. */
        struct { struct ASTNode *left; Token op; struct ASTNode *right; } binary;
        /* `op operand` (`-x`, `~x`, `not x`); the operand is required. */
        struct { Token op; struct ASTNode *operand; } unary;
        /* `condition ? then_expr : else_expr`; all three are required. */
        struct { struct ASTNode *cond; struct ASTNode *then_expr; struct ASTNode *else_expr; } conditional;
        /* `callee(args...)`; both required. TOKEN_REGEX / TOKEN_REGEX_MATCH
           mark prelude-call sugar whose token preserves source spelling.
           A recognized intrinsic is in
           `node->sema.builtin`. */
        struct { struct ASTNode *callee; Array *args; } call;
        /* `target[index]`; both required. A folded constant index is in
           `node->sema.const_index`/`has_const_index`. */
        struct {
            struct ASTNode *target;
            struct ASTNode *index;
        } index;
        /* `target := value` declares; `target = value` updates. Both children required. */
        struct { struct ASTNode *target; struct ASTNode *value; bool is_declaration; } assign;
        /* `target op= value`; both required, `op` an assignment operator. */
        struct { struct ASTNode *target; Token op; struct ASTNode *value; } compound;
        /* `name = type { members }` — target (the type name) and the member
           table are required; the generic parameter names (`type<T, K>`) are
           NULL when the type is plain. */
        struct {
            struct ASTNode *target;
            struct ASTNode *body;
            struct ASTNode *super_type; /* optional nominal base */
            Array *type_params;   /* char* names, or NULL */
        } type_def;
        /* `name = struct BASE[N] { aliases }` — target and element (the `BASE`
           lifted out of `BASE[N]`) are required, `count` is N; the alias body
           is an optional table literal. */
        struct {
            struct ASTNode *target;
            struct ASTNode *element;
            size_t count;
            Array *fields; /* mixed inline struct: AST_PARAM declarations, else NULL */
            struct ASTNode *body;     /* optional aliases/statics; mixed fields may have statics too */
        } packed_def;
        /* `name = enum { constant = value, ... }`; target and items required. */
        struct { struct ASTNode *target; Array *items; } enum_def;
        /* `T[]` / `T[N]`; the element type is required. `has_length` false is
           the growable form, else `length` is N. */
        struct { struct ASTNode *element; size_t length; bool has_length; } array_type;
        /* `(T, U) -> R`; params (possibly empty) and the return type are
           required. A grouped type `(T)` is not a function type. */
        struct { Array *params; Array *param_moves; struct ASTNode *ret; } func_type;
        /* `Type name = value`; name, type and value are required. */
        struct {
            struct ASTNode *type;
            const char *name;
            struct ASTNode *value;
        } bind;
        /* `name = <function type>` (or `name<T> = ...` for a generic one) names
           a function type (`plans/done/function_type_aliases.md`); the keyword
           form `type name = <type>` (`plans/general_type_aliases.md`) names
           any type, so the right side is a type reference either way. */
        /* `name = <function type>` (or `name<T> = ...` for a generic one) names
           a function type (`plans/done/function_type_aliases.md`); the keyword
           form `type name = <type>` (`plans/general_type_aliases.md`) names
           any type, so the right side is a type reference either way. */
        struct { const char *name; struct ASTNode *type; Array *type_params; } type_alias;
        /* One table member: `[target.]member = value` — member and value are
           required; `target` is NULL only for the enclosing type's static form
           (`::member = value`), which `is_static` marks. */
        struct { struct ASTNode *target; const char *member; Token member_tok; struct ASTNode *value; struct ASTNode *declared_type; bool is_static; bool is_declaration; } member_assign;
        /* `object.member` / `object::member`; both required. */
        struct { struct ASTNode *object; const char *member; Token member_tok; bool is_static; } member_access;
        /* A `{ ... }` literal; each field is a member form (AST_ASSIGN,
           AST_BIND or AST_MEMBER_ASSIGN). */
        struct { Array *fields; } table;
        /* Two forms that never mix: `[]` and `[a, b]` list `elements` (which
           may be empty), `[expr; n]` sets `repeat` and `count_expr` and
           leaves the element list empty. A folded repeat count is in
           `node->sema.count`/`count_const`. */
        struct {
            Array *elements;          /* `[a, b, c]` */
            struct ASTNode *repeat;   /* `[expr; n]`: the element, or NULL */
            struct ASTNode *count_expr;
        } array;
        /* A number, string or char literal (one kind each). `value` is the
           text: decimal digits for a number (a float keeps its `f` suffix),
           the unescaped bytes for a string (NUL-terminated; an embedded `\0`
           makes `len` exceed strlen), the decimal code for a char. */
        struct { const char *value; size_t len; } literal;
        /* `a.b::c`; parts is non-empty. `is_global` marks `$name`; the
           resolved symbols are in `node->sema.syms`. */
        struct { Array *parts; bool is_global; } path; // parts: PathSegment*
        /* `"text ${expr} ..."`; each part is a text chunk (AST_STRING_LITERAL)
           or an expression. */
        struct { Array *parts; } interpolated;
        /* A whole file. */
        struct { Array *stmts; } program;
        /* `return` / `return expr`; `value` is NULL for the bare form. */
        struct { struct ASTNode *value; } ret;
        /* `if cond block [else block | if]`; condition and then-branch are
           required, the else branch is a block or a nested if. */
        struct { struct ASTNode *cond; struct ASTNode *then_branch; struct ASTNode *else_branch; } if_stmt;
        /* `while cond block`; both required. */
        struct { struct ASTNode *cond; struct ASTNode *body; } while_stmt;
        /* `switch expr { cases }`; the matched value and the case list are
           required, `default_body` is NULL when there is no `default`. */
        struct {
            struct ASTNode *expr;       /* the value being matched */
            Array *cases;               /* Array of AST_CASE */
            struct ASTNode *default_body;
        } switch_stmt;
        /* `case value [.. hi] [if guard] block`; value and body are required. */
        struct {
            struct ASTNode *value;      /* the case value, or a range's lower bound */
            struct ASTNode *range_hi;   /* a range's upper bound, or NULL */
            struct ASTNode *guard;      /* `if cond`, or NULL */
            struct ASTNode *body;
        } case_stmt;
        /* `for (init; cond; step) block`; every header part is optional (a
           NULL part is one the grammar left out), the body is required. */
        struct {
            struct ASTNode *init;   /* run once, before the loop */
            struct ASTNode *cond;   /* tested before each iteration */
            struct ASTNode *step;   /* run after each iteration */
            struct ASTNode *body;
        } for_stmt;
        /* `use "path"`; the path is the token's contents (possibly empty). */
        struct { const char *path; } use;
        /* A function literal, `(params) [-> T] block`; params and body are
           required, `ret_type` is NULL when the return type is omitted.
           Captures, the nesting id and the generic instantiation are in
           `node->sema`. */
        struct {
            Array *params;
            Array *move_captures; /* AST_PATH*: explicit construction-time captures */
            struct ASTNode *ret_type;
            struct ASTNode *body;
            /* Generic functions (`plans/done/generics.md` Phase 7): the declaration
               carries the parameter names, the declaration collects a clone
               per instantiation, and each clone carries its argument types. */
            Array *type_params;  /* char* names, on the declaration */
        } func;
        /* `extern name(params) [-> ret]`; name and params are required, the
           return type is NULL when omitted. The bound native is in
           `node->sema.native_id`. */
        struct { const char *name; Array *params; struct ASTNode *ret_type;
                 const char *library; } extern_def;
        struct { const char *name; const char *library; Array *declarations; } extern_block;
        /* One parameter, `[typeRef] name [= expr]`; a receiver-type-only parameter
           (`(int)`) has no name, a bare `(x)` no type — never neither. */
        struct { struct ASTNode *type; const char *name; struct ASTNode *default_value; bool moves; } param;
        /* `{ statements }`. */
        struct { Array *stmts; } block;
    } as;
} ASTNode;

ASTNode *ast_node_new(Arena *arena, NodeType type, Token token);

/* The kind's name (`"AST_IF"`), for diagnostics and coverage reports;
   `"?"` for a value that is not a kind. */
const char *ast_kind_name(NodeType kind);

/* Structural invariants of a freshly parsed tree: every child the grammar
   requires is present, every list holds the form it should, and no SEMA field
   has been written yet. Walks the whole tree, prints each violation as
   `ast_validate: line N: AST_X: <problem>` to stderr, and returns how many
   were found (0 for a well-formed tree). Run it before checking — the
   annotations are part of the contract. The parser test runs it over the
   parse corpus after every error-free parse. */
size_t ast_validate(const ASTNode *node);

/* The same check without printing, for callers that only need the count
   (the parser fuzzer shrinks a failing input with it). */
size_t ast_validate_quiet(const ASTNode *node);

/* Call `visit` for every direct child node of `node` — the statement lists,
   the child expressions and the type arguments included — passing `ctx`
   through. `src/lsp/query.c`'s `scan` walks the same shape in its own
   switch; keep the two in step. */
void ast_for_each_child(ASTNode *node, void *ctx, void (*visit)(ASTNode *, void *));
ASTNode *ast_table_field_value(ASTNode *table, const Symbol *field);
bool ast_table_fields_independent(ASTNode *table);
/* Resolved method sugar reuses its receiver as argument zero. Evaluating
   analyses must visit that expression once, through the argument list. */
bool ast_call_shares_receiver(const ASTNode *call);

/* A deep copy of `node` (children included) in `arena`. Sema's annotations are
   not carried over — `type`/`sym`, a path's `syms`, a function literal's
   `upvalues` and `func_id` start clear — so the copy can be checked
   independently. This is how a generic type body is instantiated
   (`plans/done/generics.md`). */
ASTNode *ast_clone(Arena *arena, ASTNode *node);

#endif // OBY_AST_H

#ifndef OBY_TYPE_H
#define OBY_TYPE_H

#include <stddef.h>
#include <stdbool.h>
#include "compiler/lexer.h"
#include "core/arena.h"
#include "core/array.h"

typedef struct Type Type;
typedef struct Scope Scope;
typedef struct Symbol Symbol;
typedef struct ASTNode ASTNode;   /* compiler/ast.h */

/* The kind of a resolved type. */
typedef enum {
    TYPE_UNKNOWN,   /* not resolved yet (error if it survives checking) */
    TYPE_VOID,      /* no value, e.g. `() { return }` */
    TYPE_NULL,      /* the type of the `null` literal */
    TYPE_PACKED,    /* fixed-width stack value: byte, int, uint, ... */
    TYPE_OBJ,       /* heap object: object, `{}` types */
    TYPE_STRING,    /* built-in String primitive */
    TYPE_ARRAY,     /* T[n] fixed, T[] growable */
    TYPE_ENUM,      /* a named set of integer constants */
    TYPE_REFERENCE, /* raw address of inline/reference/opaque storage */
    TYPE_FUNC,      /* (params) -> ret */
    TYPE_CVALIST,   /* callback-duration borrowed C va_list */
    TYPE_CFUNC,     /* raw C function pointer; base is the exact Oby signature */
    TYPE_INCOMPLETE, /* declared identity with no value layout; only ref<T> is usable */
} TypeKind;

/* What a symbol names. */
typedef enum {
    SYM_TYPE,       /* a type name */
    SYM_VALUE,      /* a value (slot / global) */
    SYM_FUNC,       /* a function */
    SYM_MEMBER,     /* a member of a type (static or instance) */
} SymbolKind;

struct Symbol {
    bool concurrency_mutated; /* conservative write/address-exposure scan */
    Symbol *inherited_from; /* corresponding storage member in an ancestor */
    Symbol *method_family; /* root declaration of an override family */
    Symbol *generic_template; /* synthetic slot: the generic method family */
    Array *method_args; /* synthetic slot's concrete type arguments */
    Array *virtual_instances; /* generic family: its synthetic dispatch slots */
    Symbol *virtual_slot; /* concrete generic callable's instance dispatch slot */
    bool overrides;
    const char *name;
    bool type_parameter;
    bool address_taken;
    bool owning_binding;
    bool manual_binding;
    bool conditional_cleanup;
    Type *type;
    ASTNode *init;      /* instance member: the initializer from the type body,
                           applied when a `{}` literal omits the member */
    SymbolKind kind;
    bool is_private;    /* accessible only to declaring_type */
    Type *declaring_type;
    bool is_static;     /* member accessed with `::` */
    bool is_method;     /* an instance method with an implicit `self` */
    bool is_receiver;   /* the method's borrowed `self` parameter */
    bool is_owned;      /* a local eligible for scope cleanup if it does not escape */
    bool is_moved;      /* this owning local has transferred its value */
    Symbol *ownership_root; /* first owner of this allocation, or NULL */
    Symbol *borrow_owner;   /* owner this alias was created from, or NULL */
    Symbol *ownership_callee; /* root: direct call that must guarantee ownership */
    Symbol *ownership_array_source; /* root: owns a value extracted from this array */
    Symbol *borrowed_slot_owner; /* this alias borrows a field or element of this root */
    const struct StoragePath *borrowed_path; /* that borrow's storage path
                                                (`owner.field...`, ownership.h) */
    Array *conditional_borrows; /* StoragePath*: the branch projections a
                                   computed local alias can borrow */
    ASTNode *callback_literal; /* literal behind a locally bound function value */
    bool is_callback_parameter; /* function value supplied by the caller */
    bool borrowed_parameter_value; /* value may borrow from a non-owning parameter */
    Array *slot_loans; /* StoragePath*: origins of borrowed elements held by this binding */
    Array *slot_aliases; /* StoragePath*: storage bindings reached through this alias */
    bool scoped_parameter_alias; /* named alias of a verified call-duration borrow */
    Array *function_targets; /* implementations that may be assigned to this binding */
    Array *value_pack; /* compile-time-only AST_PARAM sequence, including empty */
    bool function_target_unknown;
    ASTNode *ownership_initializer; /* root's original expression */
    bool owns_array_slots;  /* every value placed in this array is owned or shared */
    bool owns_array_field;  /* an instance field used as owning array storage */
    bool field_replaced;
    Array *ownership_slot_calls; /* result guarantees needed for owned array slots */
    bool ownership_escapes; /* root: uses require the legacy lifetime rules */
    bool global_ownership_escapes; /* a global has a use that can expose its value */
    bool global_lifetime_dynamic; /* reassigned, or accessed from a function */
    bool global_written_from_function; /* a call could replace the global during a borrow */
    bool ownership_moved;   /* root: an explicit transfer requires scoped ownership */
    bool ownership_returned; /* root: an owning local can leave the function */
    bool ownership_destructive_store; /* root: may replace or extract a tagged slot */
    bool returns_owned;     /* direct named function returns a releasable heap value */
    bool returns_owned_elements; /* direct array result owns all elements when requested */
    bool function_reassigned; /* a direct call cannot trust the original body */
    bool binding_reassigned; /* a returned borrow cannot trust the original binding */
    int native_id;      /* for extern symbols: supplied declaration index, else -1 */
    ptrdiff_t slot;           /* global slot / field index; -1 for locals */
    int func_id;        /* compiled-function index, else -1 */
    int def_func;       /* function nesting id that declared this local, -1 otherwise */
    bool is_global;     /* defined at global scope or a static member */
    bool is_generic;    /* a generic function declaration: a template with no storage */
    const char *decl_file; /* a generic template's file: its body is checked there */
    bool is_alias;      /* a function-type alias declaration (`plans/done/function_type_aliases.md`) */
    ASTNode *decl;      /* that declaration: a generic function literal, or the alias statement */
    bool has_const;     /* integer compile-time constant (enum item) */
    bool is_enum_item;  /* an item of an enum type (with or without a constant) */
    long long const_value;
    Token decl_tok;     /* the declaration's name token, for tooling; zeroed = unknown */
    Symbol *next;       /* next overload with the same name */
};

bool symbol_has_scoped_ownership(const Symbol *sym);
bool symbol_accessible(const Symbol *sym, const Type *owner);
bool symbol_owns_array_slots(const Symbol *sym);
bool symbol_can_return_contents(const Symbol *sym);

/* A lexical scope: a name -> symbol mapping with a parent link. */
struct Scope {
    Scope *parent;
    Array *symbols;     /* Array of Symbol* */
};

struct Type {
    Type *super_type; /* nominal superclass, separate from array/packed base */
    ASTNode *definition;
    ASTNode *super_node;
    Scope *definition_scope;
    unsigned members_state, body_state;
    Type *referent; /* ref<T>: transparent access, non-owning storage */
    bool is_namespace; /* compile-time declaration scope, not an object value */
    bool generic_object; /* structural object allocated by a bare table literal */
    TypeKind kind;
    const char *name;
    /* The qualified name of a type declared as a member (`io::Open`), else
       NULL: `type_str` prefers it, so diagnostics and native signatures read
       the way the script writes them. */
    const char *qual_name;
    /* The symbol this type's declaration defined — in the global scope for a
       top-level type, in the owner's members scope for a member type. Where a
       declared type's own name is looked up (method receivers, type
       positions), this is the symbol to find; there is no global name to
       lean on (`plans/qualified_type_declarations.md`). */
    Symbol *decl_sym;
    size_t size;        /* packed: byte width; array: element count (0 = unknown);
                           obj: bytes of field storage (set by the layout pass) */
    Array *packed_fields; /* mixed inline struct: Symbol*, declaration order */
    size_t alignment;   /* mixed inline struct: maximum field alignment */
    size_t count;       /* packed aggregate: element count (0 = scalar) */
    bool is_float;      /* packed: floating-point (float, double) vs integer */
    bool is_bool;       /* distinct scalar, canonical 0/1 and C _Bool ABI */
    bool laid_out;      /* obj: field offsets assigned */
    Type *base;         /* packed: underlying type; array: element type */
    Scope *members;     /* obj: static + instance members */
    size_t field_count; /* obj: number of instance member slots assigned */
    /* obj: the type body's initializer statements (`member.member = value`),
       in source order. They run on every construction, so a `{}` literal of
       this type emits them — the type body itself is never generated as an
       object. A `{}` literal's own initializers are its fields, not these. */
    Array *initializers;
    /* function */
    Type **params;
    bool *param_moves;
    size_t param_count;
    bool c_variadic;
    size_t c_fixed; /* C declaration/call-site fixed parameter count */
    Type *ret;
    /* Generic types (`plans/done/generics.md`). A *template* is the `type<T>`
       recipe: it is never a value type and owns no members. An *instance* is a
       concrete nominal type created per argument list and interned, so one
       argument list is one type. */
    Array *type_params;   /* template: parameter names (char*) */
    Array *type_args;     /* instance: the argument types (Type*) */
    Array *instances;     /* template: instances made from it (Type*) */
    Type *origin;         /* instance: the template */
    ASTNode *inst_body;   /* template: the parsed body; instance: its checked clone */
    /* template: the source an instantiated body's diagnostics belong to (it
       may be another file — the prelude's generics, say). */
    const char *src_file;
    const char *src_source;
    bool is_template;
    bool callback_handle; /* trusted prelude Callback template */
    bool thread_handle; /* trusted prelude Thread template */
    bool thread_outcome; /* trusted prelude ThreadOutcome template */
    bool has_type_pack; /* template's last type parameter binds a pack */
    bool is_type_pack; /* compile-time-only ordered types in params/param_count */
    Token decl_tok;     /* the declaration's name token, for tooling; zeroed = unknown */
    /* instance: where it was instantiated. The body check can be deferred
       (`pending_insts`), so the use site has to travel with the type — an
       error in the body is reported there, with the body as a note. */
    Token use_tok;
    const char *use_file;
    const char *use_source;
};

/* Owns the built-in types. User types are interned through the same arena. */
typedef struct {
    Arena *arena;
    Array *all;         /* every Type created, for the layout passes */
    Type *unknown;
    Type *void_type;
    Type *null_type;
    Type *byte;
    Type *bool_type;
    Type *c_va_list;
    Type *object;
    Type *string;
    Type *float_type;
    Type *double_type;
    Type *int_type;
    Type *uint_type;
    Type *int8_type;
    Type *uint16_type;
    Type *int64_type;
    Type *uint64_type;
} TypeContext;

void type_context_init(TypeContext *tc, Arena *arena);
Type *type_new(TypeContext *tc, TypeKind kind, const char *name);
Type *type_packed(TypeContext *tc, const char *name, Type *base, size_t size);
/* A packed aggregate: `count` elements of `element`, byte-tight. */
Type *type_packed_aggregate(TypeContext *tc, const char *name, Type *element, size_t count);
/* A packed floating-point type (`float`, `double`). */
Type *type_float(TypeContext *tc, const char *name, size_t size);
Type *type_obj(TypeContext *tc, const char *name);
/* The built-in String primitive. */
Type *type_string(TypeContext *tc, const char *name);
/* `length` 0 means an unknown-length (growable) array. Array types are
   interned: one shape is one `Type*`. */
Type *type_array(TypeContext *tc, Type *element, size_t length);
Type *type_reference(TypeContext *tc, Type *referent);
Type *type_cfunc(TypeContext *tc, Type *signature);
bool type_owns_value(const Type *type);
bool type_is_subtype(const Type *value, const Type *base);
bool type_is_storage_reference(const Type *type);
/* `underlying` is the integer type the constants are stored as. */
Type *type_enum(TypeContext *tc, const char *name, Type *underlying);
/* Function types are interned too (same parameter and return types). */
Type *type_func(TypeContext *tc, Type **params, size_t count, Type *ret);
Type *type_c_variadic(TypeContext *tc, Type **params, size_t count, Type *ret, size_t fixed);
Type *type_func_modes(TypeContext *tc, Type **params, const bool *moves, size_t count, Type *ret);
/* Interned compile-time type sequences; never a runtime value or C ABI type. */
Type *type_pack(TypeContext *tc, Type *const *elements, size_t count);
bool type_param_moves(const Type *type, size_t index);

/* A generic template: `type<T, ...>`, with no members until instantiated. */
Type *type_template(TypeContext *tc, const char *name, Array *params);
/* The instance of `template` for `args` (Array of Type*), interned: the same
   template and argument list always give the same Type. `name` is the display
   name used by diagnostics (`Box<int>`). */
Type *type_instance(TypeContext *tc, Type *template, Array *args, const char *name);
/* The interned instance for `template`/`args`, or NULL. */
Type *type_instance_find(TypeContext *tc, Type *template, Array *args);

/* The number of bytes a value of `t` occupies on the VM stack. A tagged value
   is a pointer; packed values are byte-tight. */
size_t type_size(const Type *t);

/* The natural alignment of a value of `t`: what a C struct would give it. The
   object layout uses it, so a `{}` object's fields are readable as a C
   struct. */
size_t type_align(const Type *t);

/* Render `t` into `buf` for diagnostics and tooling (e.g. `Box<int>[]`,
   `(int, String) -> void`). Always NUL-terminates. */
void type_str(const Type *t, char *buf, size_t cap);

/* True for the unsigned integer types (`byte`, `uint16`, `uint`, `uint64`). Used by the
   numeric conversion rules and to pick the VM kind. */
bool type_is_unsigned(const Type *t);

/* True when a value of `t` is a heap pointer (String, Array, `{}`, function,
   closure, null) rather than packed bytes. */
bool type_is_tagged(const Type *t);
bool type_is_thread(const Type *type);
bool type_is_thread_outcome(const Type *type);
bool type_is_thread_resource(const Type *type);
bool type_is_callback(const Type *type);
bool type_is_runtime_resource(const Type *type);

/* Scopes. */
Scope *scope_new(Arena *arena, Scope *parent);
Symbol *scope_define(Arena *arena, Scope *scope, const char *name, Type *type,
                     SymbolKind kind, bool is_static);
Symbol *scope_lookup_local(Scope *scope, const char *name);
Symbol *scope_lookup(Scope *scope, const char *name);


/* Inline aggregate layout (homogeneous or named mixed fields). */
Type *type_packed_element(const Type *type, size_t index);
size_t type_packed_offset(const Type *type, size_t index);
size_t type_packed_member_offset(const Type *type, const Symbol *member);

bool type_packed_has_padding(const Type *type);

uint64_t type_native_abi_hash(Arena *arena, const Type *function);
const char *type_c_signature_json(Arena *arena, const Type *signature);

#endif // OBY_TYPE_H

#include <stdlib.h>
#include <string.h>
#include "bytecode/function.h"

Function *function_new(const char *name) {
    Function *f = (Function *)ob_alloc(OBJ_FUNC, sizeof(Function));
    if (!f) return NULL;
    function_init(f, name);
    return f;
}

void function_init(Function *f, const char *name) {
    f->base.kind = OBJ_FUNC;
    f->base.flags = OBJ_F_CONST;   /* the program owns it */
    size_t name_size = name ? strlen(name) + 1 : 0;
    char *owned_name = name_size ? malloc(name_size) : NULL;
    if (owned_name) memcpy(owned_name, name, name_size);
    f->name = owned_name;
    f->code = NULL;
    f->code_len = 0;
    f->code_cap = 0;
    f->consts = NULL;
    f->const_count = 0;
    f->const_cap = 0;
    f->param_count = 0;
    f->parameter_bytes = 0;
    f->result_bytes = 0;
    f->result_drop = DROP_NONE;
    f->align_frame = false;
    f->frame_size = 0;
    f->up_count = 0;
    f->up_off = NULL;
    f->up_size = NULL;
    f->up_total = 0;
    f->schema = NULL;
    f->imports = NULL;
    f->capture_drop = DROP_NONE;
    f->cleanups = NULL;
    f->cleanup_count = 0;
    f->storage = NULL;
    memset(&f->concurrency, 0, sizeof f->concurrency);
}

/* Function names and constant strings are owned by the artifact, including
   codegen-built functions; no pointer into the compiler arena survives. */
void function_free(Function *f) {
    free((char *)f->name);
    f->name = NULL;
    for (size_t i = 0; i < f->const_count; i++) {
        if (f->consts[i].kind == CONST_STRING) string_free(f->consts[i].as.str);
    }
    free(f->code);
    free(f->consts);
    free(f->up_off);
    free(f->up_size);
    free(f->cleanups);
    free(f->concurrency.parameters);
    free(f->concurrency.captures);
    free(f->concurrency.globals);
    memset(&f->concurrency, 0, sizeof f->concurrency);
    f->cleanups = NULL;
    f->cleanup_count = 0;
    f->code = NULL;
    f->consts = NULL;
    f->up_off = NULL;
    f->up_size = NULL;
    f->code_len = f->code_cap = 0;
    f->const_count = f->const_cap = 0;
    f->up_count = f->up_total = 0;
}

void function_emit(Function *f, Instruction ins) {
    if (f->code_len == f->code_cap) {
        size_t cap = f->code_cap ? f->code_cap * 2 : 16;
        Instruction *p = (Instruction *)realloc(f->code, cap * sizeof(Instruction));
        if (!p) return;
        f->code = p;
        f->code_cap = cap;
    }
    f->code[f->code_len++] = ins;
}

bool function_concurrency_valid(const Function *f, size_t global_size) {
    const FunctionConcurrency *c = &f->concurrency;
    if (!c->checked) return !c->calls_native && !c->effects && !c->body_effects &&
        !c->capture_effects && !c->result_transfer && !c->scoped_borrows && !c->parameters && !c->captures && !c->global_count && !c->globals;
    if ((c->effects & ~CONCURRENCY_ALL_EFFECTS) ||
        c->effects != (c->body_effects | c->capture_effects) ||
        (c->result_transfer & ~CONCURRENCY_ALL_TRANSFER_REQUIREMENTS) ||
        (c->scoped_borrows & ~CONCURRENCY_ALL_PARAMETER_EFFECTS) || f->param_count < 0 ||
        (f->param_count && !c->parameters) || (f->up_count && (!c->captures || !f->up_off || !f->up_size)) ||
        (c->global_count && !c->globals)) return false;
    size_t offset = 0;
    for (int i = 0; i < f->param_count; i++) {
        FunctionParameter p = c->parameters[i];
        if (p.offset != offset || offset > f->parameter_bytes || p.size > f->parameter_bytes - offset ||
            (p.transfer & ~CONCURRENCY_ALL_TRANSFER_REQUIREMENTS) ||
            (p.loans & ~CONCURRENCY_ALL_PARAMETER_EFFECTS) ||
            (p.scoped_loans & ~CONCURRENCY_ALL_PARAMETER_EFFECTS) ||
            (p.borrow_transfer & ~CONCURRENCY_ALL_TRANSFER_REQUIREMENTS) ||
            (p.drop != DROP_NONE && (!p.transfer || !f->schema || p.drop >= f->schema->count))) return false;
        if (p.borrow_size) {
            if (p.transfer != CONCURRENCY_TRANSFER_BORROWED || p.size != sizeof(void *) || p.drop != DROP_NONE ||
                (p.borrow_drop != DROP_NONE && (!p.borrow_transfer || !f->schema || p.borrow_drop >= f->schema->count)) ||
                (!p.borrow_indirect && (p.borrow_size != sizeof(void *) || !p.borrow_transfer))) return false;
        } else if (p.borrow_transfer || p.borrow_drop != DROP_NONE || p.borrow_indirect) return false;
        offset += p.size;
    }
    if (offset != f->parameter_bytes) return false;
    for (size_t i = 0; i < f->up_count; i++) {
        if ((c->captures[i].transfer & ~CONCURRENCY_ALL_TRANSFER_REQUIREMENTS) ||
            (c->captures[i].drop != DROP_NONE && (!c->captures[i].transfer || !f->schema || c->captures[i].drop >= f->schema->count)) ||
            f->up_off[i] > f->up_total || f->up_size[i] > f->up_total - f->up_off[i]) return false;
        for (size_t j = 0; j < i; j++)
            if (f->up_off[i] < f->up_off[j] + f->up_size[j] && f->up_off[j] < f->up_off[i] + f->up_size[i]) return false;
    }
    for (size_t i = 0; i < c->global_count; i++) {
        FunctionDependency d = c->globals[i];
        if (!d.function || d.offset > UINT32_MAX || d.offset > global_size || sizeof(void *) > global_size - d.offset) return false;
        for (size_t j = 0; j < i; j++)
            if (c->globals[j].offset == d.offset) return false;
    }
    return true;
}

bool function_scoped_borrows_valid(const Function *f, size_t count) {
    if (!f || !count || count > SIZE_MAX / sizeof(void *) || !f->concurrency.checked || f->concurrency.calls_native ||
        f->param_count < 0 || (size_t)f->param_count != count ||
        !f->concurrency.parameters || f->parameter_bytes != count * sizeof(void *) ||
        (f->concurrency.effects & ~CONCURRENCY_REFERENCE_MEMORY) || f->concurrency.capture_effects ||
        (f->concurrency.scoped_borrows & ~(CONCURRENCY_PARAMETER_READ | CONCURRENCY_PARAMETER_WRITE_INLINE)) ||
        (f->concurrency.result_transfer != CONCURRENCY_TRANSFER_INLINE &&
         f->concurrency.result_transfer != CONCURRENCY_TRANSFER_OWNED)) return false;
    for (size_t i = 0; i < count; i++) {
        FunctionParameter p = f->concurrency.parameters[i];
        if (p.moves || p.transfer != CONCURRENCY_TRANSFER_BORROWED || !p.borrow_size ||
            (p.borrow_transfer != CONCURRENCY_TRANSFER_INLINE && p.borrow_transfer != CONCURRENCY_TRANSFER_OWNED)) return false;
        if (p.borrow_transfer ? p.borrow_indirect || !f->schema || p.borrow_drop >= f->schema->count :
            !p.borrow_indirect || p.borrow_drop != DROP_NONE) return false;
    }
    if (f->concurrency.result_transfer ? f->result_bytes != sizeof(void *) || !f->schema || f->result_drop >= f->schema->count :
        f->result_drop != DROP_NONE) return false;
    for (size_t i = 0; i < f->up_count; i++)
        if (!f->concurrency.captures || f->concurrency.captures[i].transfer || f->concurrency.captures[i].moves) return false;
    return true;
}
bool function_scoped_borrow_valid(const Function *f) { return function_scoped_borrows_valid(f, 1); }

int function_add_const(Function *f, Const c) {
    /* A string in the pool is program-owned: the script must not release it
       (`object::free` ignores it), and `function_free` will. */
    if (c.kind == CONST_STRING) string_mark_const(c.as.str);
    if (f->const_count == f->const_cap) {
        size_t cap = f->const_cap ? f->const_cap * 2 : 8;
        Const *p = (Const *)realloc(f->consts, cap * sizeof(Const));
        if (!p) return -1;
        f->consts = p;
        f->const_cap = cap;
    }
    f->consts[f->const_count] = c;
    return (int)f->const_count++;
}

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

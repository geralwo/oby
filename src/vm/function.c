#include <stdlib.h>
#include "vm/function.h"

Function *function_new(const char *name) {
    Function *f = (Function *)ob_alloc(OBJ_FUNC, sizeof(Function));
    if (!f) return NULL;
    function_init(f, name);
    return f;
}

void function_init(Function *f, const char *name) {
    f->base.kind = OBJ_FUNC;
    f->base.flags = OBJ_F_CONST;   /* the program owns it */
    f->name = name;
    f->code = NULL;
    f->code_len = 0;
    f->code_cap = 0;
    f->consts = NULL;
    f->const_count = 0;
    f->const_cap = 0;
    f->param_count = 0;
    f->frame_size = 0;
    f->up_count = 0;
    f->up_off = NULL;
    f->up_size = NULL;
    f->up_total = 0;
}

/* Release a function's own storage: the code, the captured-state tables and
   the constant pool — the constants' strings included, since `function_add_const`
   is only ever handed freshly created strings (codegen, image load). `name` is
   not freed here: an image-loaded function owns its copy, a codegen-built one
   points at a literal or the frontend arena. */
void function_free(Function *f) {
    for (size_t i = 0; i < f->const_count; i++) {
        if (f->consts[i].kind == CONST_STRING) string_free(f->consts[i].as.str);
    }
    free(f->code);
    free(f->consts);
    free(f->up_off);
    free(f->up_size);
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

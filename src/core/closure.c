#include "core/closure.h"

Closure *closure_new(Function *fn, size_t up_total) {
    Closure *c = (Closure *)ob_alloc(OBJ_CLOSURE, sizeof(Closure) + up_total);
    if (!c) return NULL;
    c->fn = fn;
    c->up_total = up_total;
    return c;
}

void closure_free(Closure *c) {
    ob_free((Obj *)c);
}

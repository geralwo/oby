#include "native/memory.h"
#include "native/native.h"
#include "core/closure.h"
#include "core/string.h"
#include "core/array.h"
#include "core/object.h"
#include <stdio.h>
#include <stdlib.h>

/*
 * ob_free(object o) -> void : free a heap value.
 *
 * Manual memory management: the caller must not use the value afterwards, and
 * must not free it twice or free an alias. A string constant (a literal) and a
 * function belong to the program, not the script, so freeing them is ignored —
 * same as a number or null.
 */
typedef struct { Obj *o; } free_args;

static void nat_free(void *args, void *result) {
    (void)result;
    free_args *a = args;
    Obj *o = a->o;
    if (!o) return;
    switch (o->kind) {
        case OBJ_STRING:
            if (!string_is_const((String *)o)) string_free((String *)o);
            break;
        case OBJ_ARRAY:
            /* A view (e.g. `s.buffer`) is owned by its parent, not the caller. */
            if (o->flags & OBJ_F_OWNED) array_free((Array *)o);
            break;
        case OBJ_OBJECT: object_free((Object *)o); break;
        case OBJ_CLOSURE: closure_free((Closure *)o); break;
        default: break;   /* a function is program-owned */
    }
}

static void nat_panic(void *args, void *result) {
    (void)result;
    String *message = ((free_args *)args)->o ? (String *)((free_args *)args)->o : NULL;
    native_error(message ? string_data(message) : "panic");
}

void memory_register_natives(void) {
    native_add("ob_panic", nat_panic, "(String) -> void");
    native_add("ob_free", nat_free, "(object) -> void");
}

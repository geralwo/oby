#include <stdlib.h>
#include <string.h>
#include "core/alloc_stats.h"
#include "core/array.h"
#include "core/object.h"

#ifdef OBY_ALLOC_STATS
/* The counter a kind's allocations land in. */
static AllocKind alloc_kind(ObjKind kind) {
    switch (kind) {
        case OBJ_STRING:  return ALLOC_STRING;
        case OBJ_ARRAY:   return ALLOC_ARRAY;
        case OBJ_CLOSURE: return ALLOC_CLOSURE;
        case OBJ_FUNC:    return ALLOC_FUNC;
        case OBJ_OBJECT:
        default:          return ALLOC_OBJECT;
    }
}
#endif

Obj *ob_alloc(ObjKind kind, size_t total) {
    Obj *o = (Obj *)malloc(total);
    if (!o) return NULL;
    o->kind = (uint8_t)kind;
    o->flags = 0;
    o->pad = 0;
    o->size = (uint32_t)(total - sizeof(Obj));
    OBY_ALLOC_STAT(alloc_kind(kind), total);
    return o;
}

void ob_free(Obj *obj) {
    if (!obj) return;
    /* A pool-tracked value is freed by the frame pool at the next collect:
       freeing it here would leave the pool's entry dangling. Clearing the
       promoted mark makes the collect free it. */
    if (obj->flags & OBJ_F_POOLED) {
        obj->flags &= ~OBJ_F_PROMOTED;
        return;
    }
    /* Only an array owns a second block; every other payload rides in the
       object's own allocation. */
    if (obj->kind == OBJ_ARRAY) {
        Array *a = (Array *)obj;
        if (a->base.flags & OBJ_F_OWNED) free(a->buffer);
    }
    free(obj);
}

Object *object_new(size_t size) {
    Object *o = (Object *)ob_alloc(OBJ_OBJECT, sizeof(Object) + size);
    if (!o) return NULL;
    /* Zeroed: a tagged field reads as null, a packed field as 0. */
    memset(object_data(o), 0, size);
    return o;
}

void object_free(Object *obj) {
    ob_free((Obj *)obj);
}

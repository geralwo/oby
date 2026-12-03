#include <stdlib.h>
#include <string.h>
#include "core/alloc_stats.h"
#include "core/arena.h"
#include "core/array.h"
#include "core/object.h"
#include "core/context.h"

void ob_set_arena(Arena *arena) { runtime_context_current()->allocation_arena = arena; }
Arena *ob_arena(void) { return runtime_context_current()->allocation_arena; }

#ifdef OBY_POOL_POISON
typedef struct ContextPoisoned { Obj *value; struct ContextPoisoned *next; } Poisoned;
#endif
void ob_flush_poison(void) {
#ifdef OBY_POOL_POISON
    RuntimeContext *context = runtime_context_current();
    while (context->poisoned) {
        Poisoned *entry = context->poisoned;
        context->poisoned = entry->next;
        free(entry->value);
        free(entry);
    }
#endif
}

#ifdef OBY_ALLOC_STATS
static AllocKind alloc_kind(ObjKind kind) {
    switch (kind) {
    case OBJ_STRING: return ALLOC_STRING;
    case OBJ_ARRAY: return ALLOC_ARRAY;
    case OBJ_CLOSURE: return ALLOC_CLOSURE;
    case OBJ_FUNC: return ALLOC_FUNC;
    default: return ALLOC_OBJECT;
    }
}
#endif

Obj *ob_alloc(ObjKind kind, size_t total) {
    if (total < sizeof(Obj) || total - sizeof(Obj) > UINT32_MAX) return NULL;
    Arena *g_arena = ob_arena();
    Obj *value = g_arena ? arena_alloc(g_arena, total) : malloc(total);
    if (!value) return NULL;
    *value = (Obj){.kind = (uint8_t)kind, .flags = g_arena ? OBJ_F_ARENA : 0,
        .size = (uint32_t)(total - sizeof(Obj))};
    OBY_ALLOC_STAT(alloc_kind(kind), total);
    return value;
}

void ob_free(Obj *value) {
    if (!value || (value->flags & (OBJ_F_ARENA | OBJ_F_SCRATCH | OBJ_F_READONLY))) return;
    if (value->kind == OBJ_ARRAY && (value->flags & OBJ_F_OWNED)) free(((Array *)value)->buffer);
#ifdef OBY_POOL_POISON
    RuntimeContext *context = runtime_context_current();
    Poisoned *entry = malloc(sizeof *entry);
    if (entry) {
        memset((uint8_t *)value + sizeof(Obj), 0xDD, value->size);
        value->pad = 0xDEAD;
        *entry = (Poisoned){value, context->poisoned};
        context->poisoned = entry;
        return;
    }
#endif
    free(value);
}

Object *object_new(size_t size) {
    if (size > SIZE_MAX - sizeof(Object)) return NULL;
    Object *value = (Object *)ob_alloc(OBJ_OBJECT, sizeof(Object) + size);
    if (value) memset(object_data(value), 0, size);
    return value;
}
void object_free(Object *value) { ob_free((Obj *)value); }
void object_set_field(Object *value, size_t offset, const void *source, size_t size) {
    memmove(object_data(value) + offset, source, size);
}

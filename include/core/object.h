#ifndef OBY_OBJECT_H
#define OBY_OBJECT_H

#include <stddef.h>
#include <stdbool.h>
#include <stdint.h>

/*
 * The header every heap value starts with. `kind` says what the payload is;
 * `flags` describes shared constants and storage layout. The 8-byte header
 * contains no ownership record; cleanup uses compiler-generated typed metadata.
 * The payload follows, 8-aligned.
 *
 * `String`, `Array`, `Object`, `Closure` and `Function` are all `Obj`s; the
 * kind says which. A tagged slot on the VM stack is a bare pointer to one, so
 * the kind is the only type information the runtime carries.
 */
typedef enum {
    OBJ_STRING,
    OBJ_ARRAY,
    OBJ_OBJECT,
    OBJ_CLOSURE,
    OBJ_FUNC,
    OBJ_THREAD,
    OBJ_THREAD_OUTCOME,
    OBJ_SHARED,
    OBJ_ATOMIC,
    OBJ_CANCELLATION_SOURCE,
    OBJ_CANCELLATION_TOKEN,
    OBJ_CHANNEL,
    OBJ_CHANNEL_SEND_RESULT,
    OBJ_CHANNEL_RECEIVE_RESULT,
} ObjKind;

/* Flags */
#define OBJ_F_CONST    (1u << 0)  /* Program-owned: `free` ignores it */
#define OBJ_F_POOLED   (1u << 1)  /* Reserved legacy pool bit */
#define OBJ_F_FIXED    (1u << 2)  /* Array: cannot grow or shrink */
#define OBJ_F_OWNED    (1u << 3)  /* Array: owns its buffer */
#define OBJ_F_READONLY (1u << 4)  /* Array: a borrowed buffer, elements cannot be written */
#define OBJ_F_SCRATCH  (1u << 5)  /* The interpolation builder: reused, never freed */
#define OBJ_F_PROMOTED (1u << 6)  /* Reserved legacy promotion bit */
#define OBJ_F_ARENA    (1u << 7)  /* Frame-arena memory: the arena's reset releases it */

typedef struct Obj {
    uint8_t kind;
    uint8_t flags;
    uint16_t pad;
    uint32_t size;
} Obj;
/* Resource implementations provide their own finalizer without coupling core
   destruction to the VM/OS module that owns the resource. */
typedef struct { Obj base; void (*destroy)(Obj *); } ObjResource;

Obj *ob_alloc(ObjKind kind, size_t total);
void ob_free(Obj *obj); /* raw release; typed destruction is ob_destroy */
void ob_flush_poison(void);
typedef struct Arena Arena;
void ob_set_arena(Arena *arena);
Arena *ob_arena(void);

typedef struct Object { Obj base; } Object;
static inline uint8_t *object_data(Object *obj) { return (uint8_t *)(obj + 1); }
static inline size_t object_field_size(const Object *obj) { return obj->base.size; }
Object *object_new(size_t size);
void object_free(Object *obj);
void object_set_field(Object *obj, size_t offset, const void *value, size_t size);
#endif

#ifndef OBY_OBJECT_H
#define OBY_OBJECT_H

#include <stddef.h>
#include <stdint.h>

/*
 * The header every heap value starts with. `kind` says what the payload is;
 * `flags` is the one ownership word — `object::free`'s const check, the frame
 * pool's mark, an array's fixed/owned/read-only bits. The payload follows,
 * 8-aligned.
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
} ObjKind;

/* Flags */
#define OBJ_F_CONST    (1u << 0)  /* Program-owned: `object::free` ignores it */
#define OBJ_F_POOLED   (1u << 1)  /* Frame-owned: the pool holds an entry for it */
#define OBJ_F_FIXED    (1u << 2)  /* Array: cannot grow or shrink */
#define OBJ_F_OWNED    (1u << 3)  /* Array: owns its buffer */
#define OBJ_F_READONLY (1u << 4)  /* Array: a borrowed buffer, elements cannot be written */
#define OBJ_F_SCRATCH  (1u << 5)  /* The interpolation builder: reused, never freed */
#define OBJ_F_PROMOTED (1u << 6)  /* A durable store made it script-owned: the pool
                                     must not reclaim it */
#define OBJ_F_ARENA    (1u << 7)  /* Frame-arena memory: the arena's reset releases it */

typedef struct Obj {
    uint8_t  kind;
    uint8_t  flags;
    uint16_t pad;
    uint32_t size;   /* payload bytes, after this header */
} Obj;

/* One allocation for a heap value: the header plus `total` bytes. The payload
   is not zeroed; a constructor that needs zeros does it itself. With an arena
   set (below), the block comes from it and is marked `OBJ_F_ARENA`. */
Obj *ob_alloc(ObjKind kind, size_t total);
/* Release a heap value: the kind decides what the payload owns. */
void ob_free(Obj *obj);

/* The arena fresh values are allocated from, or NULL for the heap. The VM sets
   it around a native call or a creation whose value is frame-scoped, so the
   value (and anything the native allocates for it) dies with the frame's
   region instead of costing a `malloc`/`free` pair. */
typedef struct Arena Arena;
void   ob_set_arena(Arena *a);
Arena *ob_arena(void);

/*
 * A `{}` object (dynamic or nominal): the header plus the field bytes. The
 * compiler lays each field out at a byte offset, sized from its type, so
 * packed values are stored inline and tagged values take a pointer slot. The
 * bytes are zeroed, so a tagged field reads as null and a packed field as 0.
 */
typedef struct Object {
    Obj base;
} Object;

/* The field bytes. */
static inline uint8_t *object_data(Object *obj) {
    return (uint8_t *)(obj + 1);
}

Object *object_new(size_t size);
void    object_free(Object *obj);

#endif // OBY_OBJECT_H

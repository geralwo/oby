#ifndef OBY_ARENA_H
#define OBY_ARENA_H

#include <stddef.h>

#include "core/array.h"

typedef struct ArenaChunk {
    void *data;
    size_t size;
    size_t used;
    struct ArenaChunk *next;
} ArenaChunk;

/* A heap block the arena releases on `arena_free`: a raw `malloc`'d pointer to
   `free`, or an `Array` whose struct the arena holds and whose buffer must be
   released. */
typedef struct ArenaTrack {
    struct ArenaTrack *next;
    void *ptr;
    bool is_array;
} ArenaTrack;

typedef struct Arena {
    ArenaChunk *head;
    ArenaTrack *tracked;
} Arena;

/* A position in the arena: `arena_reset` releases everything allocated after
   it (the chunks above the mark's, and the tail of the mark's own). */
typedef struct {
    ArenaChunk *chunk;
    size_t      used;
} ArenaMark;

void arena_init(Arena *a);
void *arena_alloc(Arena *a, size_t size);
/* The current position, for a later `arena_reset`. */
ArenaMark arena_mark(const Arena *a);
/* Release everything allocated since `mark`. Never moves what is left. */
void arena_reset(Arena *a, ArenaMark mark);
/* A NUL-terminated copy of `s[0..len)`, owned by the arena. */
char *arena_strndup(Arena *a, const char *s, size_t len);
/* An `Array` that lives and dies with the arena: the struct is arena memory,
   the buffer is released by `arena_free` (it still grows with `realloc`). */
Array *arena_array_new(Arena *a, size_t size_of_element);
/* Release `p` (a `malloc`'d block) when the arena is freed. */
void arena_track_free(Arena *a, void *p);
void arena_free(Arena *a);

#endif // OBY_ARENA_H

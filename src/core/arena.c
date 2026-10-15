#include <stdlib.h>
#include <string.h>
#include "core/arena.h"

#define CHUNK_SIZE 65536

void arena_init(Arena *a) {
    a->head = NULL;
    a->tracked = NULL;
}

void *arena_alloc(Arena *a, size_t size) {
    // Align size to 8 bytes
    size = (size + 7) & ~7;

    if (a->head == NULL || a->head->used + size > a->head->size) {
        size_t alloc_size = (size > CHUNK_SIZE) ? size : CHUNK_SIZE;
        ArenaChunk *new_chunk = (ArenaChunk *)malloc(sizeof(ArenaChunk));
        if (!new_chunk) return NULL;
        new_chunk->data = malloc(alloc_size);
        if (!new_chunk->data) {
            free(new_chunk);
            return NULL;
        }
        new_chunk->size = alloc_size;
        new_chunk->used = 0;
        new_chunk->next = a->head;
        a->head = new_chunk;
    }

    void *ptr = (char *)a->head->data + a->head->used;
    a->head->used += size;
    return ptr;
}

char *arena_strndup(Arena *a, const char *s, size_t len) {
    char *copy = (char *)arena_alloc(a, len + 1);
    if (!copy) return NULL;
    memcpy(copy, s, len);
    copy[len] = '\0';
    return copy;
}

ArenaMark arena_mark(const Arena *a) {
    ArenaMark m;
    m.chunk = a->head;
    m.used = a->head ? a->head->used : 0;
    return m;
}

void arena_reset(Arena *a, ArenaMark mark) {
    /* Chunks are prepended, so everything above the mark's chunk is newer. A
       mark taken on an empty arena keeps the bottom chunk as a spare: a loop
       reuses it instead of asking the allocator for a new one every pass. */
    while (a->head && a->head != mark.chunk) {
        if (!mark.chunk && !a->head->next) {
#ifdef OBY_POOL_POISON
            memset(a->head->data, 0xDD, a->head->used);
#endif
            a->head->used = 0;
            return;
        }
        ArenaChunk *c = a->head;
        a->head = c->next;
#ifdef OBY_POOL_POISON
        memset(c->data, 0xDD, c->used);
#endif
        free(c->data);
        free(c);
    }
    if (a->head) {
#ifdef OBY_POOL_POISON
        memset((uint8_t *)a->head->data + mark.used, 0xDD, a->head->used - mark.used);
#endif
        a->head->used = mark.used;
    }
}

/* Record `ptr` so `arena_free` releases it: `is_array` decides between the
   array's buffer and a plain `free`. */
static void track(Arena *a, void *ptr, bool is_array) {
    if (!ptr) return;
    ArenaTrack *t = (ArenaTrack *)arena_alloc(a, sizeof(ArenaTrack));
    if (!t) return;
    t->ptr = ptr;
    t->is_array = is_array;
    t->next = a->tracked;
    a->tracked = t;
}

Array *arena_array_new(Arena *a, size_t size_of_element) {
    Array *arr = (Array *)arena_alloc(a, sizeof(Array));
    if (!arr) return NULL;
    array_init(arr, size_of_element);
    arr->base.flags |= OBJ_F_OWNED;
    track(a, arr, true);
    return arr;
}

void arena_track_free(Arena *a, void *p) {
    track(a, p, false);
}

void arena_free(Arena *a) {
    /* Tracked blocks first: each entry is arena memory, so read `next` before
       anything is released. */
    ArenaTrack *t = a->tracked;
    while (t) {
        ArenaTrack *next = t->next;
        if (t->is_array) {
            Array *arr = (Array *)t->ptr;
            if (arr->base.flags & OBJ_F_OWNED) free(arr->buffer);
        } else {
            free(t->ptr);
        }
        t = next;
    }
    a->tracked = NULL;

    ArenaChunk *curr = a->head;
    while (curr) {
        ArenaChunk *next = curr->next;
        free(curr->data);
        free(curr);
        curr = next;
    }
    a->head = NULL;
}

#include <stdlib.h>
#include <string.h>
#include "core/alloc_stats.h"
#include "core/arena.h"
#include "core/string.h"

static size_t calculate_hash(const char *data, size_t length) {
    size_t hash = 5381;
    for (size_t i = 0; i < length; i++) {
        hash = ((hash << 5) + hash) + data[i];
    }
    return hash;
}

/* Point the embedded view at `bytes`, which has room for `capacity` bytes. The
   view does not own the bytes, cannot grow, and marks itself read-only: a
   write through `s.buffer[i] = x` must fail (the bytes are the String's, and
   its cached hash depends on them). */
static void init_view(String *str, char *bytes, size_t capacity) {
    array_init(&str->view, 1);
    str->view.base.flags |= OBJ_F_READONLY;
    str->view.buffer = bytes;
    str->view.capacity = capacity;
    array_set_length(&str->view, str->length);
}

String *string_new_len(const char *data, size_t length) {
    /* One allocation for the header, the struct, the bytes and the view. */
    String *str = (String *)ob_alloc(OBJ_STRING, sizeof(String) + length + 1);
    if (!str) return NULL;

    char *bytes = string_data_mut(str);
    memcpy(bytes, data, length);
    bytes[length] = '\0';

    str->length = length;
    str->hash = calculate_hash(data, length);
    init_view(str, bytes, length);
    return str;
}

String *string_new(const char *data) {
    return string_new_len(data, strlen(data));
}

String *string_alloc(size_t capacity) {
    String *str = (String *)ob_alloc(OBJ_STRING, sizeof(String) + capacity + 1);
    if (!str) return NULL;

    char *bytes = string_data_mut(str);
    bytes[0] = '\0';
    str->length = 0;
    str->hash = 0;
    init_view(str, bytes, capacity);
    return str;
}

String *string_reserve(String *str, size_t capacity) {
    if (capacity <= str->view.capacity) return str;
    size_t total = sizeof(String) + capacity + 1;
    if (str->base.flags & OBJ_F_ARENA) {
        /* The block cannot be reallocated: take a fresh arena block and copy
           the header, the struct and the bytes; the old one is abandoned. */
        Arena *a = ob_arena();
        String *p = a ? (String *)arena_alloc(a, total) : NULL;
        if (!p) return NULL;
        memcpy(p, str, sizeof(String) + str->length + 1);
        p->base.size = (uint32_t)(total - sizeof(Obj));
        p->view.buffer = string_data_mut(p);
        p->view.capacity = capacity;
        OBY_ALLOC_STAT(ALLOC_STRING, total);
        return p;
    }
    String *p = (String *)realloc(str, total);
    if (!p) return NULL;
    p->base.size = (uint32_t)(total - sizeof(Obj));
    OBY_ALLOC_STAT(ALLOC_STRING, total);

    /* The bytes moved with the block: re-point the view at them. */
    p->view.buffer = string_data_mut(p);
    p->view.capacity = capacity;
    return p;
}

void string_finalize(String *str, size_t length) {
    char *bytes = string_data_mut(str);
    bytes[length] = '\0';
    str->length = length;
    str->hash = calculate_hash(bytes, length);
    array_set_length(&str->view, length);
}

void string_free(String *str) {
    /* The header, the struct, the bytes and the view are one block; a
       `s.buffer` view is not freed separately (it is not a heap array). */
    ob_free((Obj *)str);
}

String *string_concat(const String *a, const String *b) {
    size_t length = a->length + b->length;
    String *res = (String *)ob_alloc(OBJ_STRING, sizeof(String) + length + 1);
    if (!res) return NULL;

    char *bytes = string_data_mut(res);
    memcpy(bytes, string_data(a), a->length);
    memcpy(bytes + a->length, string_data(b), b->length);
    bytes[length] = '\0';

    res->length = length;
    /* DJB2 is a rolling hash: continuing `a`'s over `b` gives the hash of the
       concatenation, so the result is hashed exactly once, here. The
       expression mirrors `calculate_hash` (including `char`'s signedness). */
    size_t hash = a->hash;
    const char *pb = string_data(b);
    for (size_t i = 0; i < b->length; i++) {
        hash = ((hash << 5) + hash) + pb[i];
    }
    res->hash = hash;
    init_view(res, bytes, length);
    return res;
}

bool string_equal(const String *a, const String *b) {
    if (a == b) return true;
    if (a->length != b->length) return false;
    if (a->hash != b->hash) return false;
    return memcmp(string_data(a), string_data(b), a->length) == 0;
}

size_t string_hash(const String *str) {
    return str->hash;
}

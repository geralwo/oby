#ifndef OBY_STRING_H
#define OBY_STRING_H

#include <stddef.h>
#include <stdbool.h>
#include "core/array.h"

/*
 * String structure for the OBY VM.
 * Tracks length and hash for efficient VM operations.
 *
 * A String is a built-in primitive, not an Obj; a `Value` holds it under
 * `VAL_STRING`.
 *
 * The bytes live in the tail of the String's own allocation (see
 * `string_data`), so a string costs one `malloc`/`free` pair: the struct, the
 * bytes and the embedded `byte[]` view are a single block.
 */
typedef struct {
    size_t length;
    size_t hash;
    /* The `byte[]` handed out for `s.buffer`: `buffer` points at the string's
       bytes, `flags` marks it read-only, so the view never owns them (`ob_free`
       on it is a no-op) and cannot grow. It is materialized with the string, so
       `s.buffer` never allocates. `capacity` is the block's byte capacity (the
       reader's room in a `string_alloc` result); `length` is the string's. */
    Array  view;
} String;

/* The String's bytes: NUL-terminated, `length` bytes (an embedded NUL is
   allowed). They sit right after the struct, in the same allocation — there is
   no separate `data` pointer to free or to dangle. */
static inline const char *string_data(const String *str) {
    return (const char *)(str + 1);
}

/* The same bytes, writable: the reader's side of `string_alloc`. */
static inline char *string_data_mut(String *str) {
    return (char *)(str + 1);
}

/* A String's own flags live in its embedded view's `flags` word (the struct has
   no room of its own; the array flags only use bits 0 and 1). Bit 2 marks an
   image constant: the program owns it, so `object::free` ignores it, like a
   number. The constant pool releases it when the program does. */
#define STRING_F_CONST  (1u << 2)

static inline void string_mark_const(String *str) {
    str->view.flags |= STRING_F_CONST;
}

static inline bool string_is_const(const String *str) {
    return (str->view.flags & STRING_F_CONST) != 0;
}

/* Lifecycle */
String *string_new(const char *data);
String *string_new_len(const char *data, size_t length);
/* A String with room for `capacity` bytes and length 0: fill `string_data_mut`
   and finish with `string_finalize`. The reader's side of the one-block
   layout — no transient buffer, no copy. */
String *string_alloc(size_t capacity);
/* Grow a `string_alloc` result to hold `capacity` bytes. The bytes can move,
   so re-read `string_data_mut`; the embedded view is re-pointed here. NULL on
   failure (the original is still valid). */
String *string_reserve(String *str, size_t capacity);
/* Set the length and hash once `length` bytes are in `string_data_mut`. */
void    string_finalize(String *str, size_t length);
void    string_free(String *str);

/* Basic Operations */
String *string_concat(const String *a, const String *b);
bool    string_equal(const String *a, const String *b);
size_t  string_hash(const String *str);

#endif // OBY_STRING_H

#ifndef OBY_CLOSURE_H
#define OBY_CLOSURE_H

#include <stddef.h>
#include <stdint.h>
#include "core/object.h"

typedef struct Function Function;  /* bytecode/function.h */

/* A closure: a compiled function plus its captured state. The captured bytes
   are laid out using the function's `up_off`/`up_size` tables, so a function's
   body can find each captured value at a fixed offset. They ride in the
   closure's own allocation, after the struct. */
typedef struct Closure {
    Obj       base;
    Function *fn;
    size_t    up_total;   /* bytes of captured state in the tail */
} Closure;

/* The captured bytes. */
static inline uint8_t *closure_up(Closure *c) {
    return (uint8_t *)(c + 1);
}

Closure *closure_new(Function *fn, size_t up_total);
void     closure_free(Closure *c);

#endif // OBY_CLOSURE_H

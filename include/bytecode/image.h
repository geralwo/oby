#ifndef OBY_IMAGE_H
#define OBY_IMAGE_H

#include <stdbool.h>
#include <stddef.h>
#include "bytecode/function.h"

/* Shared artifact format. Loading and serialization depend only on the public
   bytecode/value/native-declaration contracts, never the frontend or VM.
   Native imports are bound by the runtime host when execution starts. */

typedef struct {
    Function  *entry;
    size_t     global_size;
    Function **functions;  /* every function the image holds, for freeing */
    size_t     count;
    DropSchema *schema;
    NativeImports *imports;
    BytecodeStorage *storage;
} Image;

/* Serialize `functions` (`entry_index` selects the entry) into a malloc'd
   buffer; the caller frees. NULL when a value cannot be represented (an
   unexpected constant kind, a function constant that is not in the table) or
   the arguments do not add up. */
unsigned char *image_write(Function *const *functions, size_t count,
                           size_t entry_index, size_t global_size, size_t *len);

/* Load an image into freshly allocated functions. False on bad magic, an
   unknown format version, an import-table hash mismatch, a length running past
   the buffer, or trailing bytes. */
bool image_load(const unsigned char *data, size_t len, Image *image);

/* Free everything a loaded image owns: the functions, their code and up
   tables, and the strings among their constants. */
void image_free(Image *image);

#endif // OBY_IMAGE_H

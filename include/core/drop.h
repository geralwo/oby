#ifndef OBY_DROP_H
#define OBY_DROP_H

#include <stddef.h>
#include <stdint.h>
#include <stdatomic.h>
#include "core/object.h"

/* Compiler-generated type descriptions. One immutable schema per program,
   shared by all its allocations; no allocation owner or lifetime registry. */
#define DROP_NONE UINT32_MAX
typedef struct { size_t offset; uint32_t type; } DropField;
typedef struct {
    const char *name; /* owned artifact metadata, not a compiler Type pointer */
    ObjKind kind;
    size_t stride;
    uint32_t element;
    size_t field_count;
    DropField *fields;
} DropType;
typedef struct { size_t offset; uint32_t type; } GlobalDrop;
typedef struct DropSchema {
    _Atomic size_t refs;
    size_t count;
    size_t capacity;
    DropType *types;
    size_t global_count;
    GlobalDrop *globals;
} DropSchema;

DropSchema *drop_schema_new(void);
DropSchema *drop_schema_retain(DropSchema *schema);
void drop_schema_release(DropSchema *schema);
uint32_t drop_schema_add(DropSchema *schema, ObjKind kind);
/* DROP_NONE for a missing or ambiguous name. */
uint32_t drop_schema_find(const DropSchema *schema, const char *name);
void ob_destroy(const DropSchema *schema, uint32_t type, Obj *value);

#endif

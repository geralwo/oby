#include <stdlib.h>
#include <string.h>
#include "core/drop.h"
#include "core/array.h"
#include "core/closure.h"
#include "bytecode/function.h"

DropSchema *drop_schema_new(void) {
    DropSchema *schema = calloc(1, sizeof *schema);
    if (schema) atomic_init(&schema->refs, 1);
    return schema;
}

DropSchema *drop_schema_retain(DropSchema *schema) {
    if (schema) atomic_fetch_add_explicit(&schema->refs, 1, memory_order_relaxed);
    return schema;
}

void drop_schema_release(DropSchema *schema) {
    if (!schema || atomic_fetch_sub_explicit(&schema->refs, 1, memory_order_acq_rel) != 1) return;
    for (size_t i = 0; i < schema->count; i++) {
        free((char *)schema->types[i].name);
        free(schema->types[i].fields);
    }
    free(schema->types);
    free(schema->globals);
    free(schema);
}

uint32_t drop_schema_add(DropSchema *schema, ObjKind kind) {
    if (!schema || schema->count >= DROP_NONE) return DROP_NONE;
    if (schema->count == schema->capacity) {
        size_t capacity = schema->capacity ? schema->capacity * 2 : 16;
        if (capacity < schema->capacity || capacity > SIZE_MAX / sizeof(DropType)) return DROP_NONE;
        DropType *types = realloc(schema->types, capacity * sizeof *types);
        if (!types) return DROP_NONE;
        schema->types = types;
        schema->capacity = capacity;
    }
    uint32_t index = (uint32_t)schema->count++;
    schema->types[index] = (DropType){.kind = kind, .element = DROP_NONE};
    return index;
}

void ob_destroy(const DropSchema *schema, uint32_t index, Obj *value) {
    if (!value || (value->flags & (OBJ_F_CONST | OBJ_F_READONLY | OBJ_F_SCRATCH))) return;
    if (value->kind == OBJ_THREAD || value->kind == OBJ_THREAD_OUTCOME || value->kind == OBJ_SHARED ||
        value->kind == OBJ_ATOMIC || value->kind == OBJ_CANCELLATION_SOURCE || value->kind == OBJ_CANCELLATION_TOKEN ||
        value->kind == OBJ_CHANNEL || value->kind == OBJ_CHANNEL_SEND_RESULT || value->kind == OBJ_CHANNEL_RECEIVE_RESULT) {
        ((ObjResource *)value)->destroy(value); return;
    }
    if (schema && index < schema->count) {
        const DropType *type = &schema->types[index];
        if (type->kind == OBJ_ARRAY && type->element != DROP_NONE) {
            Array *array = (Array *)value;
            for (size_t i = array->length; i > 0; i--) {
                Obj *child;
                void *slot = (char *)array->buffer + (i - 1) * type->stride;
                memcpy(&child, slot, sizeof child);
                memset(slot, 0, sizeof child);
                ob_destroy(schema, type->element, child);
            }
        } else if (type->kind == OBJ_OBJECT) {
            for (size_t i = type->field_count; i > 0; i--) {
                DropField field = type->fields[i - 1];
                Obj *child;
                void *slot = object_data((Object *)value) + field.offset;
                memcpy(&child, slot, sizeof child);
                memset(slot, 0, sizeof child);
                ob_destroy(schema, field.type, child);
            }
        } else if (type->kind == OBJ_CLOSURE && value->kind == OBJ_CLOSURE) {
            Closure *closure = (Closure *)value;
            Function *function = closure->fn;
            if (function && function->capture_drop != DROP_NONE && function->schema)
                for (size_t i = function->schema->types[function->capture_drop].field_count; i > 0; i--) {
                    DropField field = function->schema->types[function->capture_drop].fields[i - 1];
                    Obj *child;
                    void *slot = closure_up(closure) + field.offset;
                    memcpy(&child, slot, sizeof child);
                    memset(slot, 0, sizeof child);
                    ob_destroy(function->schema, field.type, child);
                }
        }
    }
    ob_free(value);
}

uint32_t drop_schema_find(const DropSchema *schema, const char *name) {
    uint32_t found = DROP_NONE;
    if (!schema || !name) return found;
    for (size_t i = 0; i < schema->count; i++) {
        if (!schema->types[i].name || strcmp(schema->types[i].name, name)) continue;
        if (found != DROP_NONE) return DROP_NONE;
        found = (uint32_t)i;
    }
    return found;
}

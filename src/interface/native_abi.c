#include <limits.h>
#include <stdarg.h>
#include "interface/native_abi.h"
static uint64_t word(uint64_t hash, uint64_t value) {
    for (unsigned i = 0; i < 8; i++) { hash ^= (unsigned char)(value >> (8 * i)); hash *= UINT64_C(0x100000001b3); }
    return hash;
}
static uint64_t type_hash(uint64_t hash, const NativeAbiType *type, unsigned depth) {
    if (!type || depth > 64 || type->kind > NATIVE_ABI_CVALIST || !type->alignment ||
        (type->alignment & (type->alignment - 1))) return 0;
    if (type->kind == NATIVE_ABI_VOID) {
        if (type->size || type->alignment != 1) return 0;
    } else if (!type->size || type->size % type->alignment) return 0;
    if ((type->kind == NATIVE_ABI_REFERENCE || type->kind == NATIVE_ABI_STRING ||
         type->kind == NATIVE_ABI_ARRAY || type->kind == NATIVE_ABI_OBJECT ||
         type->kind == NATIVE_ABI_FUNCTION || type->kind == NATIVE_ABI_CFUNCTION || type->kind == NATIVE_ABI_CVALIST) &&
        (type->size != sizeof(void *) || type->alignment != _Alignof(void *))) return 0;
    if (type->kind == NATIVE_ABI_BOOL && (type->size != 1 || type->alignment != 1)) return 0;
    hash = word(word(word(hash, type->kind), type->size), type->alignment);
    if (type->kind == NATIVE_ABI_ARRAY || type->kind == NATIVE_ABI_REFERENCE) {
        if (type->element && type->element->kind == NATIVE_ABI_CVALIST) return 0;
        hash = word(hash, type->count);
        return type_hash(hash, type->element, depth + 1);
    }
    if (type->kind == NATIVE_ABI_CVALIST) {
#if defined(__linux__) && defined(__x86_64__) && !defined(_WIN32)
        hash = word(word(hash, sizeof(va_list)), _Alignof(va_list));
#else
        return 0;
#endif
    }
    if (type->kind == NATIVE_ABI_CFUNCTION) {
        if (type->count > 64 || (type->count && !type->fields)) return 0;
        hash = word(hash, type->count);
        for (size_t i = 0; i < type->count; i++) {
            if (type->fields[i].offset || !type->fields[i].type || type->fields[i].type->kind == NATIVE_ABI_VOID) return 0;
            hash = type_hash(hash, type->fields[i].type, depth + 1);
            if (!hash) return 0;
        }
        if (type->element && type->element->kind == NATIVE_ABI_CVALIST) return 0;
        return type_hash(hash, type->element, depth + 1);
    }
    if (type->kind == NATIVE_ABI_STRUCT) {
        if (!type->count || !type->fields) return 0;
        hash = word(hash, type->count);
        size_t end = 0;
        for (size_t i = 0; i < type->count; i++) {
            const NativeAbiField *field = &type->fields[i];
            if (!field->type || field->type->kind == NATIVE_ABI_CVALIST || field->offset < end || field->offset > type->size ||
                field->type->size > type->size - field->offset || !field->type->alignment ||
                field->offset % field->type->alignment ||
                type->alignment < field->type->alignment) return 0;
            end = field->offset + field->type->size;
            hash = type_hash(word(hash, field->offset), field->type, depth + 1);
            if (!hash) return 0;
        }
    }
    return hash;
}
uint64_t native_abi_hash(const NativeAbiFunction *function) {
    if (!function || !function->result || function->result->kind == NATIVE_ABI_CVALIST || (function->count && !function->parameters)) return 0;
    uint64_t hash = word(UINT64_C(0xcbf29ce484222325), 1); /* descriptor format */
    hash = word(hash, CHAR_BIT);
    hash = word(hash, sizeof(void *));
    uint32_t endian = 1;
    hash = word(hash, *(unsigned char *)&endian);
    hash = word(hash, function->count);
    size_t offset = 0, alignment = 1;
    for (size_t i = 0; i < function->count; i++) {
        const NativeAbiType *type = function->parameters[i];
        if (!type || type->kind == NATIVE_ABI_VOID || !type->alignment ||
            type->alignment > SIZE_MAX - offset) return 0;
        offset = (offset + type->alignment - 1) / type->alignment * type->alignment;
        hash = type_hash(word(hash, offset), type, 0);
        if (!hash || type->size > SIZE_MAX - offset) return 0;
        offset += type->size;
        if (type->alignment > alignment) alignment = type->alignment;
    }
    if (alignment > SIZE_MAX - offset) return 0;
    offset = (offset + alignment - 1) / alignment * alignment;
    return type_hash(word(hash, offset), function->result, 0);
}

uint64_t native_abi_variadic_hash(const NativeAbiFunction *function, size_t fixed) {
    if (!function || !fixed || fixed > function->count || function->count > 64) return 0;
    uint64_t hash = native_abi_hash(function);
    if (!hash) return 0;
    for (size_t i = fixed; i < function->count; i++) {
        const NativeAbiType *type = function->parameters[i];
        if (!type || !((type->kind == NATIVE_ABI_SIGNED || type->kind == NATIVE_ABI_UNSIGNED) ? (type->size == 4 || type->size == 8) :
            type->kind == NATIVE_ABI_FLOAT ? type->size == 8 :
            type->kind == NATIVE_ABI_REFERENCE || type->kind == NATIVE_ABI_CFUNCTION)) return 0;
    }
    return word(word(hash, UINT64_C(0x435f564152415247)), fixed);
}

#include <string.h>
#include "compiler/type.h"
#include "interface/native_abi.h"
static NativeAbiType *describe(Arena *arena, const Type *type, unsigned depth) {
    if (!type || depth > 48) return NULL;
    NativeAbiType *out = arena_alloc(arena, sizeof *out);
    if (!out) return NULL;
    memset(out, 0, sizeof *out);
    out->size = type_size(type); out->alignment = type_align(type);
    if (type_is_storage_reference(type)) {
        out->kind = NATIVE_ABI_REFERENCE;
        out->element = describe(arena, type->referent, depth + 1);
    } else if (type->referent) return describe(arena, type->referent, depth + 1);
    else switch (type->kind) {
    case TYPE_VOID: out->kind = NATIVE_ABI_VOID; break;
    case TYPE_ENUM: return describe(arena, type->base, depth + 1);
    case TYPE_PACKED:
        if (type->count) {
            out->kind = NATIVE_ABI_STRUCT; out->count = type->count;
            NativeAbiField *fields = arena_alloc(arena, type->count * sizeof *fields);
            if (!fields) return NULL;
            out->fields = fields;
            for (size_t i = 0; i < type->count; i++) {
                fields[i].offset = type_packed_offset(type, i);
                fields[i].type = describe(arena, type_packed_element(type, i), depth + 1);
            }
        } else out->kind = type->is_bool ? NATIVE_ABI_BOOL : type->is_float ? NATIVE_ABI_FLOAT :
            type_is_unsigned(type) ? NATIVE_ABI_UNSIGNED : NATIVE_ABI_SIGNED;
        break;
    case TYPE_STRING: out->kind = NATIVE_ABI_STRING; break;
    case TYPE_ARRAY:
        out->kind = NATIVE_ABI_ARRAY; out->count = type->size;
        out->element = describe(arena, type->base, depth + 1); break;
    case TYPE_FUNC: out->kind = NATIVE_ABI_FUNCTION; break;
    case TYPE_OBJ: out->kind = NATIVE_ABI_OBJECT; break;
    default: return NULL;
    }
    return out;
}
uint64_t type_native_abi_hash(Arena *arena, const Type *function) {
    if (!function || function->kind != TYPE_FUNC) return 0;
    const NativeAbiType **parameters = arena_alloc(arena,
        (function->param_count ? function->param_count : 1) * sizeof *parameters);
    if (!parameters) return 0;
    for (size_t i = 0; i < function->param_count; i++)
        parameters[i] = describe(arena, function->params[i], 0);
    NativeAbiFunction abi = {function->param_count, parameters, describe(arena, function->ret, 0)};
    return native_abi_hash(&abi);
}

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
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
        if (type->referent->kind == TYPE_INCOMPLETE && !type->referent->referent) {
            NativeAbiType *storage = arena_alloc(arena, sizeof *storage);
            if (!storage) return NULL;
            *storage = (NativeAbiType){NATIVE_ABI_VOID, 0, 1, NULL, 0, NULL}; out->element = storage;
        } else out->element = describe(arena, type->referent, depth + 1);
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
    case TYPE_CVALIST: out->kind = NATIVE_ABI_CVALIST; break;
    case TYPE_CFUNC: {
        const Type *signature = type->base;
        if (!signature || signature->kind != TYPE_FUNC) return NULL;
        out->kind = NATIVE_ABI_CFUNCTION;
        out->count = signature->param_count;
        out->element = describe(arena, signature->ret, depth + 1);
        NativeAbiField *parameters = arena_alloc(arena, (out->count ? out->count : 1) * sizeof *parameters);
        if (!parameters) return NULL;
        out->fields = parameters;
        for (size_t i = 0; i < out->count; i++) {
            parameters[i].offset = 0;
            parameters[i].type = describe(arena, signature->params[i], depth + 1);
        }
        break;
    }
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
    return function->c_variadic ? native_abi_variadic_hash(&abi, function->c_fixed) : native_abi_hash(&abi);
}

static void write_c_type(FILE *out, const NativeAbiType *type) {
    fprintf(out, "{\"kind\":%u,\"size\":%zu,\"alignment\":%zu", type->kind, type->size, type->alignment);
    if (type->element) { fputs(",\"element\":", out); write_c_type(out, type->element); }
    if (type->kind == NATIVE_ABI_STRUCT || type->kind == NATIVE_ABI_CFUNCTION) {
        fputs(",\"fields\":[", out);
        for (size_t i = 0; i < type->count; i++) {
            if (i) fputc(',', out);
            fprintf(out, "{\"offset\":%zu,\"type\":", type->fields[i].offset);
            write_c_type(out, type->fields[i].type); fputc('}', out);
        }
        fputc(']', out);
    }
    fputc('}', out);
}
const char *type_c_signature_json(Arena *arena, const Type *signature) {
    if (!signature || signature->kind != TYPE_FUNC || signature->param_count > 64) return NULL;
    const NativeAbiType *parameters[64];
    for (size_t i = 0; i < signature->param_count; i++) parameters[i] = describe(arena, signature->params[i], 0);
    const NativeAbiType *result_type = describe(arena, signature->ret, 0);
    NativeAbiFunction abi = {signature->param_count, parameters, result_type};
    if (!native_abi_hash(&abi)) return NULL;
    char *text = NULL; size_t length = 0;
    FILE *out = open_memstream(&text, &length);
    if (!out) return NULL;
    fputs("{\"parameters\":[", out);
    for (size_t i = 0; i < signature->param_count; i++) {
        if (i) fputc(',', out);
        write_c_type(out, parameters[i]);
    }
    fputs("],\"result\":", out); write_c_type(out, result_type); fputc('}', out);
    bool ok = !ferror(out);
    if (fclose(out)) ok = false;
    const char *result = ok ? arena_strndup(arena, text, length) : NULL;
    free(text); return result;
}

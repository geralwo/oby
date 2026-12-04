#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "native/source.h"
#include "native/library.h"

/* The existing host's declaration interchange format is internal. Source users
   and deployed applications need no manifest files. The frontend remains
   independent of this encoding, libffi and library loading. */
static void quoted(FILE *out, const char *text) {
    fputc('"', out);
    for (const unsigned char *p = (const unsigned char *)text; *p; p++) {
        if (*p == '"' || *p == '\\') { fputc('\\', out); fputc(*p, out); }
        else if (*p < 32) fprintf(out, "\\u%04x", *p);
        else fputc(*p, out);
    }
    fputc('"', out);
}
static void type_name(FILE *out, const Type *type) {
    char name[256]; type_str(type, name, sizeof name); quoted(out, name);
}
static bool used(const Sema *sema, const NativeImports *imports, const SourceNative *source) {
    const NativeDecl *decl = native_catalog_at(&sema->natives, source->declaration->sema.native_id);
    return decl && native_catalog_find(&(NativeCatalog){imports->items, imports->count}, decl->name) >= 0;
}
static bool collect_type(Array *types, Type *type, unsigned depth) {
    if (!type || depth > 48) return false;
    if (type->referent) return collect_type(types, type->referent, depth + 1);
    if (type->kind != TYPE_ENUM && type->kind != TYPE_INCOMPLETE && type->kind != TYPE_CFUNC && (type->kind != TYPE_PACKED || !type->count)) return true;
    for (size_t i = 0; i < array_length(types); i++)
        if (*(Type **)array_get(types, i) == type) return true;
    if (array_length(types) >= 16384 || type->count > 16384) return false;
    array_push(types, &type);
    if (type->kind == TYPE_CFUNC) {
        if (!collect_type(types, type->base->ret, depth + 1)) return false;
        for (size_t i = 0; i < type->base->param_count; i++)
            if (!collect_type(types, type->base->params[i], depth + 1)) return false;
        return true;
    }
    for (size_t i = 0; i < type->count; i++)
        if (!collect_type(types, type_packed_element(type, i), depth + 1)) return false;
    return true;
}
static void library_version(const SourceNative *source, char version[32]) {
    /* A changed binary gets a new deployment directory, so rebuilding into the
       same dist directory never requires a user-maintained package version. */
    strcpy(version, "unavailable");
    const char *slash = strrchr(source->file, '/');
    size_t prefix = slash ? (size_t)(slash - source->file + 1) : 0;
    char *path = malloc(prefix + strlen(source->library) + 1);
    if (!path) return;
    memcpy(path, source->file, prefix);
    strcpy(path + prefix, source->library);
    FILE *input = fopen(path, "rb"); free(path);
    if (!input) return; /* Checking/disassembly also work without the binary. */
    uint64_t hash = UINT64_C(0xcbf29ce484222325);
    unsigned char bytes[8192]; size_t count;
    while ((count = fread(bytes, 1, sizeof bytes, input)) != 0)
        for (size_t i = 0; i < count; i++) { hash ^= bytes[i]; hash *= UINT64_C(0x100000001b3); }
    bool ok = !ferror(input);
    fclose(input);
    if (ok) snprintf(version, 32, "c_%016llx", (unsigned long long)hash);
}
static char *describe(Sema *sema, const NativeImports *imports, const SourceNative *first) {
    Array *types = array_new(sizeof(Type *));
    if (!types) return NULL;
    bool valid = true;
    for (size_t i = 0; i < array_length(sema->source_natives); i++) {
        SourceNative *source = array_get(sema->source_natives, i);
        if (strcmp(first->id, source->id) || !used(sema, imports, source)) continue;
        Type *function = source->declaration->type;
        valid = collect_type(types, function->ret, 0) && valid;
        for (size_t j = 0; j < function->param_count; j++)
            valid = collect_type(types, function->params[j], 0) && valid;
    }
    if (!valid) { array_destroy(types); return NULL; }
    char *text = NULL; size_t length = 0;
    FILE *out = open_memstream(&text, &length);
    if (!out) { array_destroy(types); return NULL; }
    fputs("{\"schema\":1,\"sdk\":1,\"backend\":\"libffi\",\"id\":", out);
    quoted(out, first->id);
    char version[32]; library_version(first, version);
    fputs(",\"version\":", out); quoted(out, version);
    fputs(",\"target\":", out); quoted(out, native_library_target());
    fputs(",\"source\":\"bindings.oby\",\"library\":", out); quoted(out, first->library);
    fputs(",\"files\":[],\"types\":{", out);
    for (size_t i = 0; i < array_length(types); i++) {
        Type *type = *(Type **)array_get(types, i);
        if (i) fputc(',', out);
        type_name(out, type);
        if (type->kind == TYPE_ENUM) { fputs(":{\"enum\":", out); type_name(out, type->base); fputc('}', out); continue; }
        if (type->kind == TYPE_INCOMPLETE) { fputs(":{\"incomplete\":true}", out); continue; }
        if (type->kind == TYPE_CFUNC) {
            fputs(":{\"parameters\":[", out);
            for (size_t j = 0; j < type->base->param_count; j++) {
                if (j) fputc(',', out);
                type_name(out, type->base->params[j]);
            }
            fputs("],\"result\":", out); type_name(out, type->base->ret);
            fputc('}', out);
            continue;
        }
        fprintf(out, ":{\"size\":%zu,\"alignment\":%zu,\"fields\":[", type_size(type), type_align(type));
        for (size_t j = 0; j < type->count; j++) {
            if (j) fputc(',', out);
            fprintf(out, "{\"offset\":%zu,\"type\":", type_packed_offset(type, j));
            type_name(out, type_packed_element(type, j)); fputc('}', out);
        }
        fputs("]}", out);
    }
    fputs("},\"exports\":[", out);
    bool comma = false;
    for (size_t i = 0; i < array_length(sema->source_natives); i++) {
        SourceNative *source = array_get(sema->source_natives, i);
        if (strcmp(first->id, source->id) || !used(sema, imports, source)) continue;
        ASTNode *node = source->declaration;
        Type *function = node->type;
        const NativeDecl *decl = native_catalog_at(&sema->natives, node->sema.native_id);
        if (comma) fputc(',', out);
        comma = true;
        fputs("{\"name\":", out); quoted(out, decl->name);
        fputs(",\"symbol\":", out); quoted(out, node->as.extern_def.name);
        fputs(",\"signature\":", out); quoted(out, decl->signature);
        fprintf(out, ",\"abi_hash\":\"%016llx\",\"parameters\":[", (unsigned long long)decl->abi_hash);
        for (size_t j = 0; j < function->param_count; j++) {
            if (j) fputc(',', out);
            type_name(out, function->params[j]);
        }
        if (function->c_variadic) fprintf(out, "],\"variadic\":true,\"fixed_parameters\":%zu,\"result\":", function->c_fixed);
        else fputs("],\"result\":", out);
        type_name(out, function->ret);
        fputs(",\"borrows_arguments\":true,\"returns_owned\":false}", out);
    }
    fputs("]}", out);
    bool ok = !ferror(out);
    if (fclose(out)) ok = false;
    array_destroy(types);
    if (!ok) { free(text); return NULL; }
    return text;
}
bool native_source_attach(NativeProject *project, Sema *sema, NativeImports *imports,
                         char *error, size_t capacity) {
    for (size_t i = 0; i < array_length(sema->source_natives); i++) {
        SourceNative *source = array_get(sema->source_natives, i);
        if (!used(sema, imports, source)) continue;
        bool seen = false;
        for (size_t j = 0; j < imports->requirement_count; j++)
            if (!strcmp(imports->requirements[j].id, source->id)) seen = true;
        if (seen) continue;
        char *metadata = describe(sema, imports, source);
        if (!metadata) {
            snprintf(error, capacity, "cannot describe C library '%s': allocation or type budget exceeded", source->library);
            return false;
        }
        bool ok = native_project_add_inline(project, source->file, metadata, imports, error, capacity);
        free(metadata);
        if (!ok) return false;
    }
    return true;
}

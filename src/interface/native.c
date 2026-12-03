#include <stdlib.h>
#include <string.h>
#include "interface/native.h"
int native_catalog_find(const NativeCatalog *catalog, const char *name) {
    if (catalog && name) for (size_t i = 0; i < catalog->count; i++)
        if (!strcmp(catalog->items[i].name, name)) return (int)i;
    return -1;
}
const NativeDecl *native_catalog_at(const NativeCatalog *catalog, int id) {
    return catalog && id >= 0 && (size_t)id < catalog->count ? &catalog->items[id] : NULL;
}
static char *copy_text(const char *text) {
    if (!text) return NULL;
    size_t size = strlen(text) + 1;
    char *copy = malloc(size);
    if (copy) memcpy(copy, text, size);
    return copy;
}
NativeImports *native_imports_copy(const NativeCatalog *catalog) {
    NativeImports *imports = calloc(1, sizeof *imports);
    if (!imports) return NULL;
    size_t count = catalog ? catalog->count : 0;
    imports->items = count ? calloc(count, sizeof *imports->items) : NULL;
    if (count && !imports->items) { free(imports); return NULL; }
    imports->count = count;
    for (size_t i = 0; i < count; i++) {
        imports->items[i] = catalog->items[i];
        imports->items[i].name = copy_text(catalog->items[i].name);
        imports->items[i].signature = copy_text(catalog->items[i].signature);
        if (!imports->items[i].name || (catalog->items[i].signature && !imports->items[i].signature)) {
            native_imports_free(imports); return NULL;
        }
    }
    return imports;
}
void native_imports_free(NativeImports *imports) {
    if (!imports) return;
    for (size_t i = 0; i < imports->count; i++) {
        free((char *)imports->items[i].name);
        free((char *)imports->items[i].signature);
    }
    for (size_t i = 0; i < imports->requirement_count; i++) {
        free(imports->requirements[i].id); free(imports->requirements[i].version);
        free(imports->requirements[i].manifest); free(imports->requirements[i].metadata);
    }
    free(imports->requirements);
    free(imports->items); free(imports);
}
static uint64_t hash_text(uint64_t hash, const char *text) {
    const unsigned char *p = (const unsigned char *)(text ? text : "");
    do { hash ^= *p; hash *= UINT64_C(0x100000001b3); } while (*p++);
    return hash;
}
uint64_t native_catalog_hash(const NativeCatalog *catalog) {
    uint64_t hash = UINT64_C(0xcbf29ce484222325);
    if (catalog) for (size_t i = 0; i < catalog->count; i++) {
        const NativeDecl *d = &catalog->items[i];
        hash = hash_text(hash, d->name); hash = hash_text(hash, d->signature);
        hash = hash_text(hash, d->borrows_arguments ? "borrow" : "");
        hash = hash_text(hash, d->returns_owned ? "owned" : "");
        for (unsigned j = 0; j < 8; j++) {
            hash ^= (unsigned char)(d->abi_hash >> (j * 8)); hash *= UINT64_C(0x100000001b3);
        }
    }
    return hash;
}

bool native_imports_require(NativeImports *imports, const char *id,
                            const char *version, const char *manifest) {
    if (!imports || !id || !version || !manifest) return false;
    for (size_t i = 0; i < imports->requirement_count; i++)
        if (!strcmp(imports->requirements[i].id, id))
            return !strcmp(imports->requirements[i].version, version) &&
                !strcmp(imports->requirements[i].manifest, manifest);
    NativeRequirement requirement = {copy_text(id), copy_text(version), copy_text(manifest), NULL};
    if (!requirement.id || !requirement.version || !requirement.manifest) {
        free(requirement.id); free(requirement.version); free(requirement.manifest); return false;
    }
    NativeRequirement *next = realloc(imports->requirements,
        (imports->requirement_count + 1) * sizeof *next);
    if (!next) { free(requirement.id); free(requirement.version); free(requirement.manifest); return false; }
    imports->requirements = next;
    imports->requirements[imports->requirement_count++] = requirement;
    return true;
}
uint64_t native_imports_hash(const NativeImports *imports) {
    NativeCatalog catalog = {imports ? imports->items : NULL, imports ? imports->count : 0};
    uint64_t hash = native_catalog_hash(&catalog);
    hash = hash_text(hash, "package requirements v2");
    if (imports) for (size_t i = 0; i < imports->requirement_count; i++) {
        hash = hash_text(hash, imports->requirements[i].id);
        hash = hash_text(hash, imports->requirements[i].version);
        hash = hash_text(hash, imports->requirements[i].manifest);
        hash = hash_text(hash, imports->requirements[i].metadata);
    }
    return hash;
}

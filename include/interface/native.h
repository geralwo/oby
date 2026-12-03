#ifndef OBY_NATIVE_INTERFACE_H
#define OBY_NATIVE_INTERFACE_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Declarations are data: language checking and bytecode never need native code. */
typedef struct {
    const char *name;
    const char *signature;
    bool borrows_arguments;
    bool returns_owned;
    uint64_t abi_hash; /* zero: legacy built-in declaration; packages require a layout hash */
} NativeDecl;
typedef struct { const NativeDecl *items; size_t count; } NativeCatalog;
typedef struct {
    char *id, *version, *manifest;
    char *metadata; /* optional embedded C declaration data; no sidecar file */
} NativeRequirement;
typedef struct {
    NativeDecl *items;
    size_t count;
    NativeRequirement *requirements;
    size_t requirement_count;
} NativeImports;
int native_catalog_find(const NativeCatalog *catalog, const char *name);
const NativeDecl *native_catalog_at(const NativeCatalog *catalog, int id);
NativeImports *native_imports_copy(const NativeCatalog *catalog);
void native_imports_free(NativeImports *imports);
uint64_t native_catalog_hash(const NativeCatalog *catalog);
uint64_t native_imports_hash(const NativeImports *imports);
bool native_imports_require(NativeImports *imports, const char *id,
                            const char *version, const char *manifest);

/* The runner provides implementations. The VM only sees this host contract. */
typedef void (*NativeFn)(void *args, void *result);
/* A resolved call owns no object; its host keeps context/code alive through VM cleanup.
   `function` bridges the existing uniform natives without casting function pointers. */
typedef struct NativeBinding NativeBinding;
struct NativeBinding {
    void *context;
    NativeFn function;
    const char *(*invoke)(const NativeBinding *binding, void *args, void *result);
};
typedef struct {
    void *context;
    NativeBinding (*resolve)(void *context, const NativeDecl *declaration);
} NativeHost;
#endif

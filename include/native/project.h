#ifndef OBY_NATIVE_PROJECT_H
#define OBY_NATIVE_PROJECT_H
#include "native/package.h"
typedef struct NativeProject NativeProject;
/* Metadata only: these functions never load or initialize native code. */
NativeProject *native_project_read(const char *entry, const char *override,
    char *error, size_t capacity);
NativeProject *native_project_for_image(const NativeImports *imports,
    const char *artifact, const char *override, char *error, size_t capacity);
NativeCatalog native_project_catalog(const NativeProject *project);
/* Application/tool glue supplies checked source declarations as embedded data. */
bool native_project_add_inline(NativeProject *project, const char *source,
    const char *metadata, NativeImports *imports, char *error, size_t capacity);
bool native_project_attach(const NativeProject *project, NativeImports *imports,
    char *error, size_t capacity);
/* Loading is explicit and belongs on the VM caller/main thread. Setup/loading/
   mutation/destruction require exclusive host ownership, outside VM execution.
   After setup, catalog/resolve metadata may be read concurrently; SDK calls
   still follow per-instance exclusion and library/device affinity contracts. */
bool native_project_load(NativeProject *project, const NativeImports *imports,
    char *error, size_t capacity);
const NativeHost *native_project_host(const NativeProject *project);
bool native_project_deploy(const NativeProject *project, const NativeImports *imports,
    const char *output, char *error, size_t capacity);
void native_project_free(NativeProject *project);
#endif

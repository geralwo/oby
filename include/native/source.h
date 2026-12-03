#ifndef OBY_NATIVE_SOURCE_H
#define OBY_NATIVE_SOURCE_H
#include "compiler/sema.h"
#include "native/project.h"
/* Development-tool glue only. Neither the frontend nor the runner depends on it. */
bool native_source_attach(NativeProject *project, Sema *sema, NativeImports *imports,
                         char *error, size_t capacity);
#endif

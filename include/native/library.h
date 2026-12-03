#ifndef OBY_NATIVE_LIBRARY_H
#define OBY_NATIVE_LIBRARY_H
#include <stddef.h>
#include <stdbool.h>
#include "sdk/native_package.h"
void *native_library_open(const char *path, const char *version,
    const ObyNativePackageV1 **descriptor, char *error, size_t capacity);
void *native_library_open_raw(const char *path, char *error, size_t capacity);
bool native_library_symbol(void *handle, const char *name, void (**function)(void), char *error, size_t capacity);
void native_library_close(void *handle);
const char *native_library_target(void);
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "native/library.h"
#if defined(__linux__)
#include <dlfcn.h>
#elif defined(_WIN32)
#include <windows.h>
#endif
const char *native_library_target(void) {
#if defined(_WIN32) && defined(_M_X64)
    return "x86_64-windows-msvc";
#elif defined(_WIN32) && defined(__x86_64__)
    return "x86_64-windows-gnu";
#elif defined(__linux__) && defined(__x86_64__)
    return "x86_64-linux-gnu";
#elif defined(__linux__) && defined(__aarch64__)
    return "aarch64-linux-gnu";
#else
    return "unsupported";
#endif
}
void *native_library_open(const char *path, const char *version,
    const ObyNativePackageV1 **descriptor, char *error, size_t capacity) {
    *descriptor = NULL;
#if defined(__linux__)
    void *library = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (!library) { snprintf(error, capacity, "cannot load adapter '%s': %s", path, dlerror()); return NULL; }
    void *entry_symbol = dlsym(library, "oby_native_package_v1");
    void *version_symbol = dlsym(library, "oby_native_package_version_v1");
    ObyNativePackageEntryV1 entry = NULL;
    const char *(*get_version)(void) = NULL;
    /* POSIX defines dlsym's function-symbol conversion. Keep it in this shim. */
    _Static_assert(sizeof entry == sizeof entry_symbol, "POSIX function symbol size");
    _Static_assert(sizeof get_version == sizeof version_symbol, "POSIX version symbol size");
    memcpy(&entry, &entry_symbol, sizeof entry);
    memcpy(&get_version, &version_symbol, sizeof get_version);
    if (!entry || !get_version) {
        snprintf(error, capacity, "adapter '%s' is missing versioned package entry symbols", path);
        dlclose(library); return NULL;
    }
    const char *actual = get_version();
    if (!actual || strcmp(actual, version)) {
        snprintf(error, capacity, "adapter '%s' version mismatch: required %s, found %s", path, version, actual ? actual : "null");
        dlclose(library); return NULL;
    }
    *descriptor = entry();
    if (!*descriptor) { snprintf(error, capacity, "adapter '%s' returned no descriptor", path); dlclose(library); return NULL; }
    return library;
#else
    (void)version;
    snprintf(error, capacity, "native package loading is unsupported on this platform: %s", path);
    return NULL;
#endif
}
void *native_library_open_raw(const char *path, char *error, size_t capacity) {
#if defined(__linux__)
    void *library = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (!library) snprintf(error, capacity, "cannot load C library '%s': %s", path, dlerror());
    return library;
#elif defined(_WIN32)
    /* UTF-8 package paths are converted for native Windows loading. */
    int length = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, NULL, 0);
    wchar_t *wide = length ? malloc((size_t)length * sizeof *wide) : NULL;
    if (!wide) { snprintf(error, capacity, "cannot convert C library path"); return NULL; }
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, wide, length);
    HMODULE library = LoadLibraryW(wide); free(wide);
    if (!library) snprintf(error, capacity, "cannot load C library '%s' (Windows error %lu)", path, (unsigned long)GetLastError());
    return library;
#else
    snprintf(error, capacity, "C library loading is unsupported on this platform: %s", path);
    return NULL;
#endif
}
bool native_library_symbol(void *handle, const char *name, void (**function)(void), char *error, size_t capacity) {
    *function = NULL;
#if defined(__linux__)
    dlerror();
    void *symbol = dlsym(handle, name);
    const char *failure = dlerror();
    if (failure || !symbol) { snprintf(error, capacity, "missing C symbol '%s': %s", name, failure ? failure : "null symbol"); return false; }
    _Static_assert(sizeof *function == sizeof symbol, "POSIX function symbol size");
    memcpy(function, &symbol, sizeof *function); return true;
#elif defined(_WIN32)
    FARPROC symbol = GetProcAddress((HMODULE)handle, name);
    if (!symbol) { snprintf(error, capacity, "missing C symbol '%s' (Windows error %lu)", name, (unsigned long)GetLastError()); return false; }
    _Static_assert(sizeof *function == sizeof symbol, "Windows function symbol size");
    memcpy(function, &symbol, sizeof *function); return true;
#else
    (void)handle; snprintf(error, capacity, "C symbol lookup is unsupported: %s", name); return false;
#endif
}
void native_library_close(void *handle) {
#if defined(__linux__)
    if (handle) dlclose(handle);
#elif defined(_WIN32)
    if (handle) FreeLibrary((HMODULE)handle);
#else
    (void)handle;
#endif
}

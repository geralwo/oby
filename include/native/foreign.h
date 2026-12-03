#ifndef OBY_NATIVE_FOREIGN_H
#define OBY_NATIVE_FOREIGN_H
#include "interface/native.h"
struct json_value_s;
typedef struct NativeForeign NativeForeign;
/* Reads declaration data only; never opens a shared library. */
NativeForeign *native_foreign_read(struct json_value_s *types, struct json_value_s *exports,
    char *error, size_t capacity);
NativeCatalog native_foreign_catalog(const NativeForeign *foreign);
/* Load/free require exclusive host ownership. Loaded declaration/call metadata
   is immutable; per-call scratch is independent. Concurrent calls still require
   a thread-safe upstream function and host services, plus valid borrowed inputs. */
bool native_foreign_load(NativeForeign *foreign, const char *path, char *error, size_t capacity);
const NativeHost *native_foreign_host(const NativeForeign *foreign);
void native_foreign_free(NativeForeign *foreign);
#endif

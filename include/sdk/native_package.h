#ifndef OBY_SDK_NATIVE_PACKAGE_H
#define OBY_SDK_NATIVE_PACKAGE_H
#include <stddef.h>
#include <stdint.h>
#include "interface/native_abi.h"
#define OBY_NATIVE_SDK_VERSION 1u
#define OBY_NATIVE_SERVICE_STRING_READ 1u
#define OBY_NATIVE_SERVICE_STRING_CREATE 2u
#define OBY_NATIVE_SERVICE_BYTES_READ 4u
#define OBY_NATIVE_SERVICE_BYTES_WRITE 8u
#define OBY_NATIVE_BORROWS_ARGUMENTS 1u
#define OBY_NATIVE_RETURNS_OWNED 2u
#define OBY_NATIVE_BYTES_WRITE 1u
/* Values are opaque Oby handles. Do not dereference them in an adapter.
   Views borrow bytes for the call. New string handles transfer to Oby only
   after successful return; adapters must release unfinished results on error. */
typedef struct ObyHostServicesV1 {
    uint32_t version, size;
    void *context;
    const char *(*string_view)(void *context, const void *value, const char **data, size_t *length);
    const char *(*string_create)(void *context, const char *data, size_t length, void **value);
    const char *(*bytes_view)(void *context, void *value, uint32_t flags, void **data, size_t *length);
    void (*string_release)(void *context, void *unfinished_value);
} ObyHostServicesV1;
/* State and services are explicit. Errors must remain valid until the call
   returns to the host (constant or package-state storage, never a local buffer).
   The standard host rejects overlapping/reentrant calls on the same instance.
   Separate instances may overlap: adapters must synchronize library globals and
   obey upstream device/thread affinity. Setup/close never race calls. */
typedef const char *(*ObyNativeCallV1)(void *state, const ObyHostServicesV1 *services,
                                    void *arguments, void *result);
typedef struct {
    const char *name, *signature;
    const NativeAbiFunction *abi;
    uint32_t flags;
    ObyNativeCallV1 call;
} ObyNativeExportV1;
typedef struct {
    uint32_t version, size, pointer_size, little_endian;
    const char *id;
    uint32_t required_services;
    size_t export_count;
    const ObyNativeExportV1 *exports;
    /* On failure, publish any partial state through out_state so close can
       unwind it. Errors must survive until close; the host copies them first. */
    const char *(*open)(const ObyHostServicesV1 *services, void **out_state);
    void (*close)(void *state);
} ObyNativePackageV1;
/* Dynamic adapters will export this symbol. Static adapters can return their
   descriptor through a package-specific getter instead. No VM globals needed. */
typedef const ObyNativePackageV1 *(*ObyNativePackageEntryV1)(void);
typedef const char *(*ObyNativePackageVersionV1)(void);
#endif

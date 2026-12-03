#ifndef OBY_NATIVE_PACKAGE_HOST_H
#define OBY_NATIVE_PACKAGE_HOST_H
#include "interface/native.h"
#include "sdk/native_package.h"
typedef struct NativePackageInstance NativePackageInstance;
const ObyHostServicesV1 *native_package_services(void);
/* Per-VM/package instance. Descriptor/code and service context must outlive it.
   Keep the instance alive through VM/global cleanup, then destroy it. */
NativePackageInstance *native_package_create(const ObyNativePackageV1 *descriptor,
    const ObyHostServicesV1 *services, char *error, size_t error_capacity);
void native_package_destroy(NativePackageInstance *instance);
NativeCatalog native_package_catalog(const NativePackageInstance *instance);
const NativeHost *native_package_host(const NativePackageInstance *instance);
#endif

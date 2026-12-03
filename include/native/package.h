#ifndef OBY_NATIVE_PACKAGE_HOST_H
#define OBY_NATIVE_PACKAGE_HOST_H
#include "interface/native.h"
#include "sdk/native_package.h"
typedef struct NativePackageInstance NativePackageInstance;
const ObyHostServicesV1 *native_package_services(void);
/* Per-VM/package instance. Descriptor/code and service context must outlive it.
   Keep the instance alive through VM/global cleanup, then destroy it. One call
   at a time: overlapping/reentrant invocation fails before entering adapter code.
   Distinct instances may run concurrently if the library/services permit it.
   Idle migration is subject to adapter/device affinity. Create/destroy and
   descriptor/service lifetimes require host synchronization; destroy never races
   calls or catalog/host readers. Returned errors belong to the calling runtime
   context and remain valid until its next native call or disposal. */
NativePackageInstance *native_package_create(const ObyNativePackageV1 *descriptor,
    const ObyHostServicesV1 *services, char *error, size_t error_capacity);
void native_package_destroy(NativePackageInstance *instance);
NativeCatalog native_package_catalog(const NativePackageInstance *instance);
const NativeHost *native_package_host(const NativePackageInstance *instance);
#endif

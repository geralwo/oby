#include <stdlib.h>
#include <string.h>
#include <stdatomic.h>
#include "native/package.h"
#include "core/string.h"
#include "core/array.h"
#include "core/context.h"

typedef struct {
    struct NativePackageInstance *instance;
    const ObyNativeExportV1 *export;
} PackageCall;
struct NativePackageInstance {
    const ObyNativePackageV1 *descriptor;
    ObyHostServicesV1 services;
    void *state;
    NativeDecl *declarations;
    PackageCall *calls;
    NativeHost host;
    _Atomic bool active;
};
static const char *string_view(void *context, const void *value, const char **data, size_t *length) {
    (void)context;
    if (!value || ((const Obj *)value)->kind != OBJ_STRING) return "expected a non-null String";
    const String *string = value;
    *data = string_data(string); *length = string->length;
    return NULL;
}
static const char *string_create(void *context, const char *data, size_t length, void **value) {
    (void)context;
    *value = NULL;
    if ((!data && length) || length > UINT32_MAX - sizeof(String) - 1) return "invalid String length";
    String *string = string_new_len(data ? data : "", length);
    if (!string) return "out of memory creating String";
    *value = string;
    return NULL;
}
static const char *bytes_view(void *context, void *value, uint32_t flags, void **data, size_t *length) {
    (void)context;
    if (flags & ~OBY_NATIVE_BYTES_WRITE) return "unsupported byte-buffer view flags";
    if (!value || ((Obj *)value)->kind != OBJ_ARRAY || ((Array *)value)->size_of_element != 1)
        return "expected a non-null byte array";
    Array *array = value;
    if ((flags & OBY_NATIVE_BYTES_WRITE) && (array->base.flags & OBJ_F_READONLY))
        return "cannot modify a read-only byte buffer";
    *data = array->buffer; *length = array->length;
    return NULL;
}
static void string_release(void *context, void *value) {
    (void)context; string_free(value);
}
const ObyHostServicesV1 *native_package_services(void) {
    static const ObyHostServicesV1 services = {OBY_NATIVE_SDK_VERSION, sizeof services, NULL,
        string_view, string_create, bytes_view, string_release};
    return &services;
}
static void copy_error(char *destination, size_t capacity, const char *message) {
    if (!destination || !capacity) return;
    size_t length = 0;
    while (length + 1 < capacity && message[length]) length++;
    memmove(destination, message, length);
    destination[length] = 0;
}
static const char *package_invoke(const NativeBinding *binding, void *args, void *result) {
    PackageCall *call = binding->context;
    NativePackageInstance *instance = call->instance;
    if (atomic_exchange_explicit(&instance->active, true, memory_order_acquire))
        return "native package instance is already active; use a separate instance for concurrent calls";
    const char *error = call->export->call(instance->state, &instance->services, args, result);
    if (error) {
        RuntimeContext *context = runtime_context_current();
        copy_error(context->native_error, sizeof context->native_error, error);
        error = context->native_error;
    }
    atomic_store_explicit(&instance->active, false, memory_order_release);
    return error;
}
static NativeBinding package_resolve(void *context, const NativeDecl *declaration) {
    NativePackageInstance *instance = context;
    for (size_t i = 0; i < instance->descriptor->export_count; i++) {
        const NativeDecl *provided = &instance->declarations[i];
        if (!strcmp(declaration->name, provided->name)) {
            if (!declaration->signature || strcmp(declaration->signature, provided->signature) ||
                declaration->abi_hash != provided->abi_hash ||
                declaration->borrows_arguments != provided->borrows_arguments ||
                declaration->returns_owned != provided->returns_owned) return (NativeBinding){0};
            return (NativeBinding){&instance->calls[i], NULL, package_invoke};
        }
    }
    return (NativeBinding){0};
}
static bool services_available(const ObyHostServicesV1 *services, uint32_t required) {
    if (!services || services->version != OBY_NATIVE_SDK_VERSION || services->size < sizeof *services ||
        required & ~(OBY_NATIVE_SERVICE_STRING_READ | OBY_NATIVE_SERVICE_STRING_CREATE |
                     OBY_NATIVE_SERVICE_BYTES_READ | OBY_NATIVE_SERVICE_BYTES_WRITE)) return false;
    if ((required & OBY_NATIVE_SERVICE_STRING_READ) && !services->string_view) return false;
    if ((required & OBY_NATIVE_SERVICE_STRING_CREATE) && (!services->string_create || !services->string_release)) return false;
    if ((required & (OBY_NATIVE_SERVICE_BYTES_READ | OBY_NATIVE_SERVICE_BYTES_WRITE)) && !services->bytes_view) return false;
    return true;
}
NativePackageInstance *native_package_create(const ObyNativePackageV1 *descriptor,
    const ObyHostServicesV1 *services, char *error, size_t capacity) {
    const char *failure = NULL;
    if (error && capacity) error[0] = 0;
    if (!descriptor || descriptor->version != OBY_NATIVE_SDK_VERSION || descriptor->size < sizeof *descriptor)
        failure = "unsupported native package SDK";
    uint32_t endian = 1;
    if (!failure && (descriptor->pointer_size != sizeof(void *) ||
        descriptor->little_endian != *(unsigned char *)&endian)) failure = "native package target ABI mismatch";
    if (!failure && (!descriptor->id || !descriptor->id[0] || !descriptor->exports ||
        !descriptor->export_count || descriptor->export_count > 65535 ||
        !descriptor->open || !descriptor->close)) failure = "invalid native package descriptor";
    if (!failure && !services_available(services, descriptor->required_services)) failure = "required native host services unavailable";
    NativePackageInstance *instance = NULL;
    if (!failure) {
        instance = calloc(1, sizeof *instance);
        if (!instance) failure = "out of memory creating native package";
        else atomic_init(&instance->active, false);
    }
    if (!failure) {
        instance->descriptor = descriptor; instance->services = *services;
        instance->host = (NativeHost){instance, package_resolve};
        instance->declarations = calloc(descriptor->export_count, sizeof *instance->declarations);
        instance->calls = calloc(descriptor->export_count, sizeof *instance->calls);
        if (!instance->declarations || !instance->calls) failure = "out of memory creating native package exports";
    }
    if (!failure) for (size_t i = 0; i < descriptor->export_count; i++) {
        const ObyNativeExportV1 *item = &descriptor->exports[i];
        if (!item->name || !item->name[0] || !item->signature || !item->call ||
            item->flags & ~(OBY_NATIVE_BORROWS_ARGUMENTS | OBY_NATIVE_RETURNS_OWNED)) {
            failure = "invalid native package export"; break;
        }
        uint64_t hash = native_abi_hash(item->abi);
        if (!hash) { failure = "unsupported native package ABI descriptor"; break; }
        for (size_t j = 0; j < i; j++) if (!strcmp(item->name, descriptor->exports[j].name)) {
            failure = "duplicate native package export"; break;
        }
        if (failure) break;
        instance->declarations[i] = (NativeDecl){item->name, item->signature,
            (item->flags & OBY_NATIVE_BORROWS_ARGUMENTS) != 0,
            (item->flags & OBY_NATIVE_RETURNS_OWNED) != 0, hash};
        instance->calls[i] = (PackageCall){instance, item};
    }
    if (!failure) failure = descriptor->open(&instance->services, &instance->state);
    if (failure) {
        copy_error(error, capacity, failure);
        native_package_destroy(instance);
        return NULL;
    }
    return instance;
}
void native_package_destroy(NativePackageInstance *instance) {
    if (!instance) return;
    if (instance->state) instance->descriptor->close(instance->state);
    free(instance->declarations); free(instance->calls); free(instance);
}
NativeCatalog native_package_catalog(const NativePackageInstance *instance) {
    return instance ? (NativeCatalog){instance->declarations, instance->descriptor->export_count} : (NativeCatalog){0};
}
const NativeHost *native_package_host(const NativePackageInstance *instance) {
    return instance ? &instance->host : NULL;
}

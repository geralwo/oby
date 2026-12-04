#ifndef OBY_NATIVE_ABI_H
#define OBY_NATIVE_ABI_H
#include <stddef.h>
#include <stdint.h>
/* Plain, target-specific declaration data shared by producers and adapters.
   No frontend, VM or object representation is part of this interface. */
typedef enum {
    NATIVE_ABI_VOID, NATIVE_ABI_SIGNED, NATIVE_ABI_UNSIGNED, NATIVE_ABI_FLOAT,
    NATIVE_ABI_STRING, NATIVE_ABI_ARRAY, NATIVE_ABI_OBJECT, NATIVE_ABI_FUNCTION,
    NATIVE_ABI_STRUCT, NATIVE_ABI_REFERENCE, NATIVE_ABI_BOOL, NATIVE_ABI_CFUNCTION, NATIVE_ABI_CVALIST
} NativeAbiKind;
typedef struct NativeAbiType NativeAbiType;
typedef struct { size_t offset; const NativeAbiType *type; } NativeAbiField;
struct NativeAbiType {
    uint32_t kind;
    size_t size, alignment;
    const NativeAbiType *element;
    size_t count;
    const NativeAbiField *fields;
};
typedef struct {
    size_t count;
    const NativeAbiType *const *parameters;
    const NativeAbiType *result;
} NativeAbiFunction;
/* Zero indicates an invalid or unsupported (e.g. recursive) descriptor. */
uint64_t native_abi_hash(const NativeAbiFunction *function);
uint64_t native_abi_variadic_hash(const NativeAbiFunction *function, size_t fixed);
#endif

#ifndef OBY_NATIVE_CALL_H
#define OBY_NATIVE_CALL_H
#include <stdbool.h>
#include <stddef.h>
#include "interface/native_abi.h"

typedef struct NativeCSignature NativeCSignature;
typedef struct NativeCClosure NativeCClosure;
/* Arguments use the VM's tight, sequential parameter layout. C layout and
   libffi scratch never alias those input bytes. Descriptors own all metadata. */
NativeCSignature *native_c_signature_read(const char *json, char *error, size_t capacity);
void native_c_signature_free(NativeCSignature *signature);
size_t native_c_argument_bytes(const NativeCSignature *signature);
size_t native_c_result_bytes(const NativeCSignature *signature);
bool native_c_call(NativeCSignature *signature, void (*pointer)(void),
                   const void *arguments, void *result, char *error, size_t capacity);
/* False returns an ABI-safe zero to C. The entry must copy its diagnostic. */
typedef bool (*NativeCEntry)(void *context, const void *arguments, void *result,
                            char *error, size_t capacity);
NativeCClosure *native_c_closure_new(NativeCSignature *signature, NativeCEntry entry,
                                    void *context, char *error, size_t capacity);
void (*native_c_closure_pointer(const NativeCClosure *closure))(void);
void native_c_closure_free(NativeCClosure *closure);
/* Each C invocation owns a scope. Nested VM entries cannot overwrite its error. */
typedef struct NativeCDeferred {
    struct NativeCDeferred *next;
    void (*release)(struct NativeCDeferred *);
} NativeCDeferred;
bool native_c_defer(NativeCDeferred *deferred);
bool native_c_has_error_scope(void);
typedef struct NativeCErrorScope {
    struct NativeCErrorScope *previous;
    char error[512];
    NativeCDeferred *deferred;
} NativeCErrorScope;
void native_c_error_begin(NativeCErrorScope *scope);
const char *native_c_error_end(NativeCErrorScope *scope);
/* Linux x86-64 System V va_list. A borrow is recognized only while its
   C callback activation is alive on the current thread. Formatting preserves
   the original list and returns malloc storage with an explicit byte length. */
bool native_c_va_supported(void);
bool native_c_va_pointer(const void *borrow, void **pointer, char *error, size_t capacity);
char *native_c_va_format(const char *format, const void *borrow, size_t *length, char *error, size_t capacity);
#endif

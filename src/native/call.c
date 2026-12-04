#include <ffi.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdalign.h>
#include <stdarg.h>
#include "native/call.h"
#include "core/arena.h"
#include "core/context.h"
#include "json.h"

#define C_MAX_ARGS 64
#define C_MAX_BYTES (1024u * 1024u)
struct NativeCSignature {
    Arena arena;
    ffi_cif cif;
    ffi_type *arguments[C_MAX_ARGS], *result;
    NativeAbiType *types[C_MAX_ARGS], *result_type;
    size_t offsets[C_MAX_ARGS], scratch_offsets[C_MAX_ARGS];
    size_t argument_bytes, result_bytes, scratch_bytes;
    size_t nodes;
};
struct NativeCClosure {
    NativeCSignature *signature; /* borrowed: outlives closure */
    ffi_closure *closure;
    void *code;
    NativeCEntry entry;
    void *context;
};
typedef struct NativeCVaBorrow {
    struct NativeCVaBorrow *previous;
    void *pointer;
} NativeCVaBorrow;
static _Thread_local NativeCVaBorrow *current_va;
bool native_c_va_supported(void) {
#if defined(__linux__) && defined(__x86_64__) && !defined(_WIN32)
    _Static_assert(sizeof(va_list) == 24 && _Alignof(va_list) == 8, "System V x86-64 va_list layout");
    return true;
#else
    return false;
#endif
}
bool native_c_va_pointer(const void *borrow, void **pointer, char *error, size_t capacity) {
    if (!native_c_va_supported()) { snprintf(error, capacity, "CVaList requires a supported target ABI"); return false; }
    for (NativeCVaBorrow *entry = current_va; entry; entry = entry->previous) if (entry == borrow) {
        if (!entry->pointer) { snprintf(error, capacity, "null C va_list"); return false; }
        *pointer = entry->pointer; return true;
    }
    snprintf(error, capacity, "CVaList is not active on this callback thread"); return false;
}
char *native_c_va_format(const char *format, const void *borrow, size_t *length, char *error, size_t capacity) {
    void *pointer;
    if (!format) { snprintf(error, capacity, "null C format string"); return NULL; }
    if (!native_c_va_pointer(borrow, &pointer, error, capacity)) return NULL;
#if defined(__linux__) && defined(__x86_64__) && !defined(_WIN32)
    va_list copy;
    va_copy(copy, *(va_list *)pointer);
    int count = vsnprintf(NULL, 0, format, copy);
    va_end(copy);
    if (count < 0) { snprintf(error, capacity, "C format conversion failed"); return NULL; }
    char *result = malloc((size_t)count + 1);
    if (!result) { snprintf(error, capacity, "out of memory formatting C arguments"); return NULL; }
    va_copy(copy, *(va_list *)pointer);
    int written = vsnprintf(result, (size_t)count + 1, format, copy);
    va_end(copy);
    if (written != count) { free(result); snprintf(error, capacity, "C format changed while copying arguments"); return NULL; }
    *length = (size_t)count; return result;
#else
    (void)length; return NULL;
#endif
}
static _Thread_local NativeCErrorScope *current_scope;
void native_c_error_begin(NativeCErrorScope *scope) {
    memset(scope, 0, sizeof *scope); scope->previous = current_scope; current_scope = scope;
}
bool native_c_has_error_scope(void) { return current_scope != NULL; }
bool native_c_defer(NativeCDeferred *deferred) {
    if (!current_scope) return false;
    NativeCErrorScope *outer = current_scope;
    while (outer->previous) outer = outer->previous;
    deferred->next = outer->deferred; outer->deferred = deferred;
    if (!outer->error[0]) snprintf(outer->error, sizeof outer->error, "cannot destroy a callback during its invocation");
    if (!current_scope->error[0]) snprintf(current_scope->error, sizeof current_scope->error, "cannot destroy a callback during its invocation");
    return true;
}
const char *native_c_error_end(NativeCErrorScope *scope) {
    while (scope->deferred) {
        NativeCDeferred *deferred = scope->deferred; scope->deferred = deferred->next;
        deferred->release(deferred);
    }
    current_scope = scope->previous;
    if (!scope->error[0]) return NULL;
    RuntimeContext *context = runtime_context_current();
    memcpy(context->native_error, scope->error, sizeof context->native_error);
    return context->native_error;
}
static void record_error(const char *message) {
    if (current_scope && !current_scope->error[0])
        snprintf(current_scope->error, sizeof current_scope->error, "%s", message);
}
typedef struct json_value_s Json;
static Json *member(Json *value, const char *name) {
    struct json_object_s *object = value ? json_value_as_object(value) : NULL;
    Json *found = NULL;
    for (struct json_object_element_s *e = object ? object->start : NULL; e; e = e->next)
        if (e->name->string_size == strlen(name) && !memcmp(e->name->string, name, strlen(name))) {
            if (found) return NULL;
            found = e->value;
        }
    return found;
}
static bool number(Json *value, size_t *out) {
    struct json_number_s *n = value ? json_value_as_number(value) : NULL;
    if (!n || !n->number_size || strspn(n->number, "0123456789") != n->number_size) return false;
    if (n->number_size > 8) return false;
    *out = (size_t)strtoul(n->number, NULL, 10); return *out <= C_MAX_BYTES;
}
static void *allocate(NativeCSignature *s, size_t size) {
    void *out = arena_alloc(&s->arena, size);
    if (out) memset(out, 0, size);
    return out;
}
static NativeAbiType *describe(NativeCSignature *s, Json *value, ffi_type **ffi, unsigned depth) {
    size_t kind, size, alignment;
    if (depth > 48 || ++s->nodes > 16384 || !number(member(value, "kind"), &kind) ||
        kind > NATIVE_ABI_CVALIST || !number(member(value, "size"), &size) ||
        !number(member(value, "alignment"), &alignment) || !alignment ||
        alignment > alignof(max_align_t) || (alignment & (alignment - 1))) return NULL;
    NativeAbiType *type = allocate(s, sizeof *type);
    if (!type) return NULL;
    *type = (NativeAbiType){(uint32_t)kind, size, alignment, NULL, 0, NULL};
    switch (kind) {
    case NATIVE_ABI_VOID: *ffi = &ffi_type_void; break;
    case NATIVE_ABI_CVALIST:
        if (!native_c_va_supported()) return NULL;
        *ffi = &ffi_type_pointer; break;
    case NATIVE_ABI_BOOL: if (size != 1) return NULL; *ffi = &ffi_type_uint8; break;
    case NATIVE_ABI_SIGNED:
        *ffi = size == 1 ? &ffi_type_sint8 : size == 2 ? &ffi_type_sint16 :
            size == 4 ? &ffi_type_sint32 : size == 8 ? &ffi_type_sint64 : NULL; break;
    case NATIVE_ABI_UNSIGNED:
        *ffi = size == 1 ? &ffi_type_uint8 : size == 2 ? &ffi_type_uint16 :
            size == 4 ? &ffi_type_uint32 : size == 8 ? &ffi_type_uint64 : NULL; break;
    case NATIVE_ABI_FLOAT: *ffi = size == 4 ? &ffi_type_float : size == 8 ? &ffi_type_double : NULL; break;
    case NATIVE_ABI_REFERENCE: {
        ffi_type *ignored;
        type->element = describe(s, member(value, "element"), &ignored, depth + 1);
        if (!type->element) return NULL;
        *ffi = &ffi_type_pointer; break;
    }
    case NATIVE_ABI_STRUCT:
    case NATIVE_ABI_CFUNCTION: {
        Json *list = member(value, "fields");
        struct json_array_s *fields = list ? json_value_as_array(list) : NULL;
        if (!fields || fields->length > 16384 || (kind == NATIVE_ABI_STRUCT && !fields->length) ||
            (kind == NATIVE_ABI_CFUNCTION && fields->length > C_MAX_ARGS)) return NULL;
        type->count = fields->length;
        NativeAbiField *items = allocate(s, (fields->length ? fields->length : 1) * sizeof *items);
        ffi_type **elements = allocate(s, (fields->length + 1) * sizeof *elements);
        size_t *offsets = allocate(s, (fields->length ? fields->length : 1) * sizeof *offsets);
        if (!items || !elements || !offsets) return NULL;
        type->fields = items;
        size_t i = 0;
        for (struct json_array_element_s *e = fields->start; e; e = e->next, i++) {
            if (!number(member(e->value, "offset"), &items[i].offset)) return NULL;
            items[i].type = describe(s, member(e->value, "type"), &elements[i], depth + 1);
            if (!items[i].type || items[i].type->kind == NATIVE_ABI_VOID) return NULL;
        }
        if (kind == NATIVE_ABI_CFUNCTION) {
            ffi_type *ignored;
            type->element = describe(s, member(value, "element"), &ignored, depth + 1);
            if (!type->element) return NULL;
            *ffi = &ffi_type_pointer;
        } else {
            ffi_type *aggregate = allocate(s, sizeof *aggregate);
            if (!aggregate) return NULL;
            aggregate->type = FFI_TYPE_STRUCT; aggregate->elements = elements;
            if (ffi_get_struct_offsets(FFI_DEFAULT_ABI, aggregate, offsets) != FFI_OK ||
                aggregate->size != size || aggregate->alignment != alignment) return NULL;
            for (i = 0; i < fields->length; i++) if (offsets[i] != items[i].offset) return NULL;
            *ffi = aggregate;
        }
        break;
    }
    default: return NULL;
    }
    if (!*ffi || (kind != NATIVE_ABI_VOID && ((*ffi)->size != size || (*ffi)->alignment != alignment)) ||
        (kind == NATIVE_ABI_VOID && (size || alignment != 1))) return NULL;
    return type;
}
static void normalize(const NativeAbiType *type, unsigned char *data) {
    if (type->kind == NATIVE_ABI_BOOL) *data = *data != 0;
    else if (type->kind == NATIVE_ABI_STRUCT)
        for (size_t i = 0; i < type->count; i++) normalize(type->fields[i].type, data + type->fields[i].offset);
}
NativeCSignature *native_c_signature_read(const char *text, char *error, size_t capacity) {
    NativeCSignature *s = calloc(1, sizeof *s);
    Json *json = text && strlen(text) <= C_MAX_BYTES ? json_parse(text, strlen(text)) : NULL;
    if (!s || !json) goto failed;
    arena_init(&s->arena);
    Json *list = member(json, "parameters");
    struct json_array_s *args = list ? json_value_as_array(list) : NULL;
    if (!args || args->length > C_MAX_ARGS) goto failed;
    const NativeAbiType *parameters[C_MAX_ARGS]; size_t i = 0;
    for (struct json_array_element_s *e = args->start; e; e = e->next, i++) {
        NativeAbiType *type = describe(s, e->value, &s->arguments[i], 0);
        if (!type || type->kind == NATIVE_ABI_VOID || type->size > C_MAX_BYTES - s->argument_bytes) goto failed;
        s->types[i] = type; parameters[i] = type;
        s->offsets[i] = s->argument_bytes; s->argument_bytes += type->size;
        s->scratch_bytes = (s->scratch_bytes + type->alignment - 1) & ~(type->alignment - 1);
        s->scratch_offsets[i] = s->scratch_bytes; s->scratch_bytes += type->size;
        if (s->scratch_bytes > C_MAX_BYTES) goto failed;
    }
    s->result_type = describe(s, member(json, "result"), &s->result, 0);
    NativeAbiFunction signature = {args->length, parameters, s->result_type};
    if (!s->result_type || !native_abi_hash(&signature) ||
        ffi_prep_cif(&s->cif, FFI_DEFAULT_ABI, (unsigned)args->length, s->result, s->arguments) != FFI_OK) goto failed;
    s->result_bytes = s->result_type->size;
    free(json); return s;
failed:
    free(json); native_c_signature_free(s);
    snprintf(error, capacity, "invalid or unsupported C function signature (or out of memory)"); return NULL;
}
void native_c_signature_free(NativeCSignature *s) { if (s) { arena_free(&s->arena); free(s); } }
size_t native_c_argument_bytes(const NativeCSignature *s) { return s->argument_bytes; }
size_t native_c_result_bytes(const NativeCSignature *s) { return s->result_bytes; }
/* libffi's call result uses ffi_arg for narrow integers; the VM uses exact widths. */
static bool narrow_integer(const NativeAbiType *type) {
    return (type->kind == NATIVE_ABI_SIGNED || type->kind == NATIVE_ABI_UNSIGNED || type->kind == NATIVE_ABI_BOOL) && type->size < sizeof(ffi_arg);
}
static void unpack_result(const NativeAbiType *type, void *result, const void *wide) {
    if (narrow_integer(type)) {
        ffi_arg bits; memcpy(&bits, wide, sizeof bits);
        if (type->size == 1) { uint8_t value = (uint8_t)bits; memcpy(result, &value, 1); }
        else if (type->size == 2) { uint16_t value = (uint16_t)bits; memcpy(result, &value, 2); }
        else { uint32_t value = (uint32_t)bits; memcpy(result, &value, 4); }
    } else if (type->size) memcpy(result, wide, type->size);
    if (type->size) normalize(type, result);
}
bool native_c_call(NativeCSignature *s, void (*pointer)(void), const void *arguments, void *result, char *error, size_t capacity) {
    if (!pointer) { snprintf(error, capacity, "null C function pointer"); return false; }
    size_t ret_offset = (s->scratch_bytes + alignof(max_align_t) - 1) & ~(alignof(max_align_t) - 1);
    size_t ret_size = s->result_bytes > sizeof(ffi_arg) ? s->result_bytes : sizeof(ffi_arg);
    max_align_t local[4096 / sizeof(max_align_t)];
    size_t bytes = ret_offset + ret_size;
    unsigned char *scratch = bytes <= sizeof local ? (unsigned char *)local : malloc(bytes);
    if (!scratch) { snprintf(error, capacity, "out of memory preparing C function call"); return false; }
    void *values[C_MAX_ARGS];
    for (unsigned i = 0; i < s->cif.nargs; i++) {
        values[i] = scratch + s->scratch_offsets[i];
        memcpy(values[i], (const unsigned char *)arguments + s->offsets[i], s->types[i]->size);
        normalize(s->types[i], values[i]);
        if (s->types[i]->kind == NATIVE_ABI_CVALIST) {
            void *borrow, *pointer; memcpy(&borrow, values[i], sizeof borrow);
            if (!native_c_va_pointer(borrow, &pointer, error, capacity)) {
                if (scratch != (unsigned char *)local) free(scratch);
                return false;
            }
            memcpy(values[i], &pointer, sizeof pointer);
        }
    }
    NativeCErrorScope scope; native_c_error_begin(&scope);
    ffi_call(&s->cif, pointer, scratch + ret_offset, values);
    const char *failure = native_c_error_end(&scope);
    if (failure) snprintf(error, capacity, "%s", failure);
    else unpack_result(s->result_type, result, scratch + ret_offset);
    if (scratch != (unsigned char *)local) free(scratch);
    return !failure;
}
static void closure_entry(ffi_cif *cif, void *result, void **arguments, void *context) {
    NativeCClosure *closure = context;
    NativeCSignature *s = closure->signature;
    size_t result_bytes = s->result_bytes > sizeof(ffi_arg) ? s->result_bytes : sizeof(ffi_arg);
    max_align_t local[4096 / sizeof(max_align_t)];
    size_t offset = (s->argument_bytes + alignof(max_align_t) - 1) & ~(alignof(max_align_t) - 1);
    size_t bytes = offset + result_bytes;
    unsigned char *scratch = bytes <= sizeof local ? (unsigned char *)local : malloc(bytes);
    if (s->result_bytes) memset(result, 0, narrow_integer(s->result_type) ? sizeof(ffi_arg) : s->result_bytes);
    if (!scratch) { record_error("out of memory entering C callback"); return; }
    NativeCVaBorrow borrows[C_MAX_ARGS], *previous_va = current_va;
    for (unsigned i = 0; i < cif->nargs; i++) {
        memcpy(scratch + s->offsets[i], arguments[i], s->types[i]->size);
        normalize(s->types[i], scratch + s->offsets[i]);
        if (s->types[i]->kind == NATIVE_ABI_CVALIST) {
            memcpy(&borrows[i].pointer, arguments[i], sizeof(void *));
            borrows[i].previous = current_va; current_va = &borrows[i];
            void *borrow = &borrows[i]; memcpy(scratch + s->offsets[i], &borrow, sizeof borrow);
        }
    }
    memset(scratch + offset, 0, result_bytes);
    char error[512] = {0};
    if (!closure->entry(closure->context, scratch, scratch + offset, error, sizeof error)) record_error(error);
    else if (s->result_bytes) {
        unsigned char *value = scratch + offset; normalize(s->result_type, value);
        if (narrow_integer(s->result_type)) {
            ffi_arg bits = 0;
            if (s->result_type->kind == NATIVE_ABI_SIGNED) {
                if (s->result_bytes == 1) { int8_t v; memcpy(&v, value, 1); bits = (ffi_arg)(ffi_sarg)v; }
                else if (s->result_bytes == 2) { int16_t v; memcpy(&v, value, 2); bits = (ffi_arg)(ffi_sarg)v; }
                else { int32_t v; memcpy(&v, value, 4); bits = (ffi_arg)(ffi_sarg)v; }
            } else {
                if (s->result_bytes == 1) { uint8_t v; memcpy(&v, value, 1); bits = v; }
                else if (s->result_bytes == 2) { uint16_t v; memcpy(&v, value, 2); bits = v; }
                else { uint32_t v; memcpy(&v, value, 4); bits = v; }
            }
            memcpy(result, &bits, sizeof bits);
        } else memcpy(result, value, s->result_bytes);
    }
    current_va = previous_va;
    if (scratch != (unsigned char *)local) free(scratch);
}
NativeCClosure *native_c_closure_new(NativeCSignature *s, NativeCEntry entry, void *context, char *error, size_t capacity) {
    NativeCClosure *closure = calloc(1, sizeof *closure);
    if (!closure) goto failed;
    closure->signature = s; closure->entry = entry; closure->context = context;
    closure->closure = ffi_closure_alloc(sizeof(ffi_closure), &closure->code);
    if (!closure->closure || ffi_prep_closure_loc(closure->closure, &s->cif, closure_entry, closure, closure->code) != FFI_OK) goto failed;
    return closure;
failed:
    native_c_closure_free(closure); snprintf(error, capacity, "cannot allocate executable C callback bridge"); return NULL;
}
void (*native_c_closure_pointer(const NativeCClosure *closure))(void) {
    void (*pointer)(void); _Static_assert(sizeof pointer == sizeof closure->code, "target C function pointer representation");
    memcpy(&pointer, &closure->code, sizeof pointer); return pointer;
}
void native_c_closure_free(NativeCClosure *closure) {
    if (closure) { if (closure->closure) ffi_closure_free(closure->closure); free(closure); }
}

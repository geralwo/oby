#include <errno.h>
#include <ffi.h>
#include <stdalign.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "native/foreign.h"
#include "native/call.h"
#include "native/library.h"
#include "native/package.h"
#include "core/arena.h"
#include "core/context.h"
#include "interface/native_abi.h"
#include "json.h"

#define MAX_ARGS 64
#define MAX_C_ARGS (MAX_ARGS * 2)
typedef struct json_value_s Json;
typedef struct ForeignType {
    NativeAbiType abi;
    ffi_type *c;
    bool incomplete;
} ForeignType;
typedef struct {
    ForeignType *type;
    size_t input, scratch, c_index;
    bool writable;
} ForeignArgument;
typedef struct {
    const char *symbol, *release_symbol;
    ffi_cif cif, release_cif;
    void (*function)(void), (*release)(void);
    ForeignArgument args[MAX_ARGS];
    ffi_type *c_args[MAX_C_ARGS], *release_args[2];
    size_t argc, c_argc, scratch_size, output, release_context;
    ForeignType *result;
} ForeignCall;
struct NativeForeign {
    Arena arena;
    NativeDecl *declarations;
    ForeignCall *calls;
    size_t count, nodes;
    bool allocation_failed;
    Json *types; /* borrowed only while reading */
    void *library;
    NativeHost host;
};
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
static const char *text(Json *value) {
    struct json_string_s *s = value ? json_value_as_string(value) : NULL;
    return s && strlen(s->string) == s->string_size ? s->string : NULL;
}
static bool number(Json *value, size_t *out) {
    struct json_number_s *n = value ? json_value_as_number(value) : NULL;
    if (!n || !n->number_size || strspn(n->number, "0123456789") != n->number_size) return false;
    errno = 0; unsigned long long result = strtoull(n->number, NULL, 10);
    if (errno || result > SIZE_MAX) return false;
    *out = (size_t)result; return true;
}
static void *allocate(NativeForeign *p, size_t size) {
    void *memory = arena_alloc(&p->arena, size);
    if (memory) memset(memory, 0, size);
    else p->allocation_failed = true;
    return memory;
}
static const char *copy(NativeForeign *p, const char *s) {
    if (!s) return NULL;
    const char *result = arena_strndup(&p->arena, s, strlen(s));
    if (!result) p->allocation_failed = true;
    return result;
}
static size_t aligned(size_t size, size_t alignment) { return (size + alignment - 1) & ~(alignment - 1); }
static ForeignType *describe(NativeForeign *p, const char *name, unsigned depth) {
    if (!name || !*name || strlen(name) > 1024 || depth > 32 || ++p->nodes > 16384) return NULL;
    ForeignType *type = allocate(p, sizeof *type);
    if (!type) return NULL;
    struct { const char *name; unsigned kind; ffi_type *c; } scalars[] = {
        {"void", NATIVE_ABI_VOID, &ffi_type_void}, {"int", NATIVE_ABI_SIGNED, &ffi_type_sint32},
        {"int64", NATIVE_ABI_SIGNED, &ffi_type_sint64}, {"byte", NATIVE_ABI_UNSIGNED, &ffi_type_uint8},
        {"bool", NATIVE_ABI_BOOL, &ffi_type_uint8},
        {"CVaList", NATIVE_ABI_CVALIST, &ffi_type_pointer},
        {"int8", NATIVE_ABI_SIGNED, &ffi_type_sint8},
        {"uint16", NATIVE_ABI_UNSIGNED, &ffi_type_uint16},
        {"uint", NATIVE_ABI_UNSIGNED, &ffi_type_uint32}, {"uint64", NATIVE_ABI_UNSIGNED, &ffi_type_uint64},
        {"float", NATIVE_ABI_FLOAT, &ffi_type_float}, {"double", NATIVE_ABI_FLOAT, &ffi_type_double}
    };
    for (size_t i = 0; i < sizeof scalars / sizeof *scalars; i++) if (!strcmp(name, scalars[i].name)) {
        if (scalars[i].kind == NATIVE_ABI_CVALIST && !native_c_va_supported()) return NULL;
        type->c = scalars[i].c;
        type->abi.kind = scalars[i].kind;
        type->abi.size = scalars[i].kind == NATIVE_ABI_VOID ? 0 : type->c->size;
        type->abi.alignment = scalars[i].kind == NATIVE_ABI_VOID ? 1 : type->c->alignment;
        return type;
    }
    size_t length = strlen(name);
    if (!strcmp(name, "String") || !strcmp(name, "byte[]") ||
        (length > 5 && !strncmp(name, "ref<", 4) && name[length - 1] == '>')) {
        type->c = &ffi_type_pointer;
        type->abi.size = sizeof(void *); type->abi.alignment = _Alignof(void *);
        if (!strcmp(name, "String")) type->abi.kind = NATIVE_ABI_STRING;
        else {
            type->abi.kind = !strcmp(name, "byte[]") ? NATIVE_ABI_ARRAY : NATIVE_ABI_REFERENCE;
            const char *element = type->abi.kind == NATIVE_ABI_ARRAY ? "byte" : arena_strndup(&p->arena, name + 4, length - 5);
            if (!element) p->allocation_failed = true;
            ForeignType *inner = describe(p, element, depth + 1);
            if (!inner || inner->abi.kind == NATIVE_ABI_STRING || inner->abi.kind == NATIVE_ABI_ARRAY) return NULL;
            type->abi.element = &inner->abi;
        }
        return type;
    }
    Json *layout = member(p->types, name);
    if (length > 7 && !strncmp(name, "cfunc<", 6) && name[length - 1] == '>') {
        Json *parameters = member(layout, "parameters");
        struct json_array_s *args = parameters ? json_value_as_array(parameters) : NULL;
        if (!args || args->length > MAX_ARGS) return NULL;
        ForeignType *result = describe(p, text(member(layout, "result")), depth + 1);
        NativeAbiField *fields = allocate(p, (args->length ? args->length : 1) * sizeof *fields);
        if (!result || result->incomplete || !fields) return NULL;
        type->c = &ffi_type_pointer;
        type->abi = (NativeAbiType){NATIVE_ABI_CFUNCTION, sizeof(void *), _Alignof(void *), &result->abi, args->length, fields};
        size_t i = 0;
        for (struct json_array_element_s *e = args->start; e; e = e->next, i++) {
            ForeignType *parameter = describe(p, text(e->value), depth + 1);
            if (!parameter || parameter->abi.kind == NATIVE_ABI_VOID) return NULL;
            fields[i] = (NativeAbiField){0, &parameter->abi};
        }
        return type;
    }
    if (member(layout, "enum")) {
        ForeignType *underlying = describe(p, text(member(layout, "enum")), depth + 1);
        if (!underlying || underlying->incomplete || (underlying->abi.kind != NATIVE_ABI_SIGNED && underlying->abi.kind != NATIVE_ABI_UNSIGNED)) return NULL;
        *type = *underlying;
        return type;
    }
    if (member(layout, "incomplete")) {
        if (member(layout, "incomplete")->type != json_type_true) return NULL;
        type->c = &ffi_type_void; type->incomplete = true;
        type->abi = (NativeAbiType){NATIVE_ABI_VOID, 0, 1, NULL, 0, NULL};
        return type;
    }
    Json *field_value = member(layout, "fields");
    struct json_array_s *fields = field_value ? json_value_as_array(field_value) : NULL;
    size_t size, alignment;
    if (!fields || !fields->length || fields->length > 16384 ||
        !number(member(layout, "size"), &size) || size > PTRDIFF_MAX || !size ||
        !number(member(layout, "alignment"), &alignment) || !alignment || alignment > alignof(max_align_t) ||
        (alignment & (alignment - 1))) return NULL;
    NativeAbiField *abi_fields = allocate(p, fields->length * sizeof *abi_fields);
    ffi_type *c = allocate(p, sizeof *c);
    ffi_type **elements = allocate(p, (fields->length + 1) * sizeof *elements);
    size_t *offsets = allocate(p, fields->length * sizeof *offsets);
    if (!abi_fields || !c || !elements || !offsets) return NULL;
    c->type = FFI_TYPE_STRUCT; c->elements = elements;
    type->c = c;
    type->abi = (NativeAbiType){NATIVE_ABI_STRUCT, size, alignment, NULL, fields->length, abi_fields};
    size_t i = 0;
    for (struct json_array_element_s *e = fields->start; e; e = e->next, i++) {
        ForeignType *field = describe(p, text(member(e->value, "type")), depth + 1);
        if (!field || field->abi.kind == NATIVE_ABI_VOID || field->abi.kind == NATIVE_ABI_STRING ||
            field->abi.kind == NATIVE_ABI_ARRAY || !number(member(e->value, "offset"), &abi_fields[i].offset)) return NULL;
        abi_fields[i].type = &field->abi; elements[i] = field->c;
    }
    if (ffi_get_struct_offsets(FFI_DEFAULT_ABI, c, offsets) != FFI_OK || c->size != size || c->alignment != alignment) return NULL;
    for (i = 0; i < fields->length; i++) if (offsets[i] != abi_fields[i].offset) return NULL;
    return type;
}
static void normalize(const NativeAbiType *type, unsigned char *data) {
    if (type->kind == NATIVE_ABI_BOOL) *data = *data != 0;
    else if (type->kind == NATIVE_ABI_STRUCT)
        for (size_t i = 0; i < type->count; i++)
            normalize(type->fields[i].type, data + type->fields[i].offset);
}
static const char *invoke(const NativeBinding *binding, void *input, void *result) {
    ForeignCall *call = binding->context;
    /* Per-invocation scratch permits reentrancy and overlapping VM input/result.
       CIFs and layouts are prepared once; small calls use stack scratch. */
    max_align_t small[4096 / sizeof(max_align_t)];
    unsigned char *bytes = call->scratch_size <= sizeof small ? (unsigned char *)small : malloc(call->scratch_size);
    if (!bytes) return "out of memory preparing C call";
    bool allocated = bytes != (unsigned char *)small;
    void *values[MAX_C_ARGS];
    const ObyHostServicesV1 *services = native_package_services();
    for (size_t i = 0; i < call->argc; i++) {
        ForeignArgument *arg = &call->args[i];
        void *slot = bytes + arg->scratch;
        const unsigned char *source = (unsigned char *)input + arg->input;
        memcpy(slot, source, arg->type->abi.size);
        normalize(&arg->type->abi, slot);
        values[arg->c_index] = slot;
        if (arg->type->abi.kind == NATIVE_ABI_CVALIST) {
            void *borrow, *pointer; char message[512]; memcpy(&borrow, source, sizeof borrow);
            if (!native_c_va_pointer(borrow, &pointer, message, sizeof message)) {
                if (allocated) free(bytes);
                RuntimeContext *context = runtime_context_current();
                snprintf(context->native_error, sizeof context->native_error, "%s", message);
                return context->native_error;
            }
            memcpy(slot, &pointer, sizeof pointer);
        } else if (arg->type->abi.kind == NATIVE_ABI_STRING) {
            void *string; memcpy(&string, source, sizeof string);
            const char *data; size_t length;
            const char *error = services->string_view(services->context, string, &data, &length);
            if (error) { if (allocated) free(bytes); return error; }
            if (memchr(data, 0, length)) { if (allocated) free(bytes); return "embedded NUL in C string argument"; }
            memcpy(slot, &data, sizeof data);
        } else if (arg->type->abi.kind == NATIVE_ABI_ARRAY) {
            void *array, *data; size_t length; memcpy(&array, source, sizeof array);
            const char *error = services->bytes_view(services->context, array,
                arg->writable ? OBY_NATIVE_BYTES_WRITE : 0, &data, &length);
            if (error) { if (allocated) free(bytes); return error; }
            memcpy(slot, &data, sizeof data);
            memcpy(bytes + arg->scratch + sizeof(void *), &length, sizeof length);
            values[arg->c_index + 1] = bytes + arg->scratch + sizeof(void *);
        }
    }
    void *returned = bytes + call->output;
    NativeCErrorScope callback_scope; native_c_error_begin(&callback_scope);
    ffi_call(&call->cif, call->function, returned, values);
    const char *callback_error = native_c_error_end(&callback_scope);
    if (callback_error) { if (allocated) free(bytes); return callback_error; }
    NativeAbiType *type = &call->result->abi;
    if (type->kind == NATIVE_ABI_VOID) { if (allocated) free(bytes); return NULL; }
    if (type->kind == NATIVE_ABI_STRING) {
        char *data; void *string = NULL; memcpy(&data, returned, sizeof data);
        const char *error = data ? services->string_create(services->context, data, strlen(data), &string) : "null C string result";
        if (data && call->release) {
            void *release_values[2];
            release_values[0] = &data;
            if (call->release_context != SIZE_MAX) {
                release_values[0] = bytes + call->args[call->release_context].scratch;
                release_values[1] = &data;
            }
            ffi_call(&call->release_cif, call->release, NULL, release_values);
        }
        if (error) { if (string) services->string_release(services->context, string); if (allocated) free(bytes); return error; }
        memcpy(result, &string, sizeof string); if (allocated) free(bytes); return NULL;
    }
    /* libffi widens small integral returns to ffi_arg, including on big-endian hosts. */
    if ((type->kind == NATIVE_ABI_SIGNED || type->kind == NATIVE_ABI_UNSIGNED || type->kind == NATIVE_ABI_BOOL) && type->size < sizeof(ffi_arg)) {
        ffi_arg wide; memcpy(&wide, returned, sizeof wide);
        if (type->size == 1) { uint8_t narrow = (uint8_t)wide; memcpy(result, &narrow, 1); }
        else if (type->size == 2) { uint16_t narrow = (uint16_t)wide; memcpy(result, &narrow, 2); }
        else if (type->size == 4) { uint32_t narrow = (uint32_t)wide; memcpy(result, &narrow, 4); }
    } else memcpy(result, returned, type->size);
    normalize(type, result);
    if (allocated) free(bytes);
    return NULL;
}
static NativeBinding resolve(void *context, const NativeDecl *d) {
    NativeForeign *p = context;
    if (!p->library) return (NativeBinding){0};
    for (size_t i = 0; i < p->count; i++) {
        NativeDecl *own = &p->declarations[i];
        if (!strcmp(own->name, d->name) && d->signature && !strcmp(own->signature, d->signature) &&
            own->abi_hash == d->abi_hash && own->borrows_arguments == d->borrows_arguments && own->returns_owned == d->returns_owned &&
            p->calls[i].function) return (NativeBinding){&p->calls[i], NULL, invoke};
    }
    return (NativeBinding){0};
}
NativeForeign *native_foreign_read(Json *types, Json *exports, char *error, size_t capacity) {
    struct json_array_s *items = exports ? json_value_as_array(exports) : NULL;
    if (!items || !items->length || items->length > 1024 || (types && !json_value_as_object(types))) {
        snprintf(error, capacity, "invalid libffi types/exports"); return NULL;
    }
    NativeForeign *p = calloc(1, sizeof *p);
    if (!p) { snprintf(error, capacity, "out of memory creating libffi package"); return NULL; }
    p->types = types; p->count = items->length; p->host = (NativeHost){p, resolve};
    p->declarations = allocate(p, p->count * sizeof *p->declarations);
    p->calls = allocate(p, p->count * sizeof *p->calls);
    bool ok = p->declarations && p->calls;
    size_t index = 0;
    for (struct json_array_element_s *e = items->start; ok && e; e = e->next, index++) {
        NativeDecl *d = &p->declarations[index]; ForeignCall *c = &p->calls[index];
        c->release_context = SIZE_MAX;
        d->name = copy(p, text(member(e->value, "name")));
        d->signature = copy(p, text(member(e->value, "signature")));
        const char *symbol = text(member(e->value, "symbol"));
        c->symbol = copy(p, symbol ? symbol : d->name);
        Json *params = member(e->value, "parameters");
        struct json_array_s *parameters = params ? json_value_as_array(params) : NULL;
        const NativeAbiType *abi_args[MAX_ARGS];
        ok = d->name && d->name[0] && d->signature && d->signature[0] && c->symbol && c->symbol[0] && parameters && parameters->length <= MAX_ARGS;
        if (!ok) break;
        for (size_t j = 0; j < index; j++) if (!strcmp(d->name, p->declarations[j].name)) ok = false;
        Json *borrows = member(e->value, "borrows_arguments");
        if (borrows && borrows->type != json_type_true) ok = false;
        d->borrows_arguments = true;
        c->argc = parameters->length;
        size_t i = 0, input_size = 0;
        for (struct json_array_element_s *a = parameters->start; ok && a; a = a->next, i++) {
            ForeignArgument *arg = &c->args[i];
            const char *name = text(a->value);
            arg->type = describe(p, name ? name : text(member(a->value, "type")), 0);
            const char *access = name ? NULL : text(member(a->value, "access"));
            if ((!name && member(a->value, "access") && !access) || !arg->type || arg->type->abi.kind == NATIVE_ABI_VOID ||
                (access && (arg->type->abi.kind != NATIVE_ABI_ARRAY || (strcmp(access, "read") && strcmp(access, "write"))))) { ok = false; break; }
            arg->writable = access && !strcmp(access, "write");
            input_size = aligned(input_size, arg->type->abi.alignment);
            arg->input = input_size; input_size += arg->type->abi.size;
            c->scratch_size = aligned(c->scratch_size, alignof(max_align_t));
            arg->scratch = c->scratch_size; arg->c_index = c->c_argc;
            if (arg->type->abi.size > SIZE_MAX - c->scratch_size - sizeof(size_t) - alignof(max_align_t)) { ok = false; break; }
            c->scratch_size += arg->type->abi.size;
            c->c_args[c->c_argc++] = arg->type->c;
            if (arg->type->abi.kind == NATIVE_ABI_ARRAY) {
                c->c_args[c->c_argc++] = sizeof(size_t) == 8 ? &ffi_type_uint64 : &ffi_type_uint32;
                c->scratch_size += sizeof(size_t);
            }
            abi_args[i] = &arg->type->abi;
        }
        c->result = describe(p, text(member(e->value, "result")), 0);
        if (!ok || !c->result || c->result->incomplete || c->result->abi.kind == NATIVE_ABI_ARRAY) { ok = false; break; }
        NativeAbiFunction abi = {c->argc, abi_args, &c->result->abi};
        Json *variadic = member(e->value, "variadic");
        bool is_variadic = variadic && variadic->type == json_type_true;
        size_t fixed = 0;
        if (is_variadic && (!number(member(e->value, "fixed_parameters"), &fixed) || !fixed || fixed > c->argc || c->c_argc != c->argc)) { ok = false; break; }
        d->abi_hash = is_variadic ? native_abi_variadic_hash(&abi, fixed) : native_abi_hash(&abi);
        d->returns_owned = c->result->abi.kind == NATIVE_ABI_STRING;
        Json *owned = member(e->value, "returns_owned");
        if (owned && owned->type != (d->returns_owned ? json_type_true : json_type_false)) { ok = false; break; }
        Json *convention = member(e->value, "calling_convention");
        if ((variadic && variadic->type != json_type_false && variadic->type != json_type_true) ||
            (convention && (!text(convention) || strcmp(text(convention), "c")))) { ok = false; break; }
        const char *hash = text(member(e->value, "abi_hash"));
        if (member(e->value, "abi_hash") && !hash) { ok = false; break; }
        if (hash && (strlen(hash) != 16 || strspn(hash, "0123456789abcdefABCDEF") != 16 || strtoull(hash, NULL, 16) != d->abi_hash)) { ok = false; break; }
        if (c->result->abi.size > SIZE_MAX - c->scratch_size - sizeof(ffi_arg) - alignof(max_align_t)) { ok = false; break; }
        c->output = aligned(c->scratch_size, alignof(max_align_t));
        c->scratch_size = c->output + (c->result->abi.size > sizeof(ffi_arg) ? c->result->abi.size : sizeof(ffi_arg));
        ok = d->abi_hash && (is_variadic ?
            ffi_prep_cif_var(&c->cif, FFI_DEFAULT_ABI, (unsigned)fixed, (unsigned)c->c_argc, c->result->c, c->c_args) :
            ffi_prep_cif(&c->cif, FFI_DEFAULT_ABI, (unsigned)c->c_argc, c->result->c, c->c_args)) == FFI_OK;
        Json *release = member(e->value, "release");
        if (ok && release) {
            c->release_symbol = copy(p, text(member(release, "symbol")));
            Json *context = member(release, "context");
            if (context && (!number(context, &c->release_context) || c->release_context >= c->argc ||
                c->args[c->release_context].type->abi.kind != NATIVE_ABI_REFERENCE)) ok = false;
            c->release_args[0] = &ffi_type_pointer; c->release_args[1] = &ffi_type_pointer;
            ok = ok && c->result->abi.kind == NATIVE_ABI_STRING && c->release_symbol && c->release_symbol[0] &&
                ffi_prep_cif(&c->release_cif, FFI_DEFAULT_ABI, context ? 2 : 1, &ffi_type_void, c->release_args) == FFI_OK;
        }
    }
    p->types = NULL;
    if (!ok) {
        if (p->allocation_failed) snprintf(error, capacity, "out of memory preparing libffi package");
        else snprintf(error, capacity, "invalid or unsupported libffi export/layout at index %zu", index ? index - 1 : 0);
        native_foreign_free(p); return NULL;
    }
    return p;
}
NativeCatalog native_foreign_catalog(const NativeForeign *p) { return p ? (NativeCatalog){p->declarations, p->count} : (NativeCatalog){0}; }
const NativeHost *native_foreign_host(const NativeForeign *p) { return p ? &p->host : NULL; }
bool native_foreign_load(NativeForeign *p, const char *path, char *error, size_t capacity) {
    if (p->library) return true;
    p->library = native_library_open_raw(path, error, capacity);
    if (!p->library) return false;
    for (size_t i = 0; i < p->count; i++) {
        ForeignCall *c = &p->calls[i];
        if (!native_library_symbol(p->library, c->symbol, &c->function, error, capacity) ||
            (c->release_symbol && !native_library_symbol(p->library, c->release_symbol, &c->release, error, capacity))) {
            native_library_close(p->library); p->library = NULL;
            for (size_t j = 0; j < p->count; j++) { p->calls[j].function = NULL; p->calls[j].release = NULL; }
            return false;
        }
    }
    return true;
}
void native_foreign_free(NativeForeign *p) {
    if (!p) return;
    native_library_close(p->library); arena_free(&p->arena); free(p);
}

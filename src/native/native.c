#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include "native/native.h"
#include "native/io.h"
#include "native/net.h"
#include "native/strings.h"
#include "native/memory.h"
#include "native/terminal.h"
#include "native/input.h"
#include "native/random.h"
#include "native/time.h"
#include "core/numbers.h"
#include "core/array.h"

typedef struct {
    const char *name;
    const char *sig;
    NativeFn fn;
    bool borrows_arguments;
    bool returns_owned;
} NativeEntry;

/* The registry is a growable array of entries; the index is the native id.
   It is process-global, matching how the VM will look natives up by id. */
static Array *g_natives = NULL;

void native_init(void) {
    if (!g_natives) g_natives = array_new(sizeof(NativeEntry));
}

int native_find(const char *name) {
    if (!g_natives || !name) return -1;
    for (size_t i = 0; i < array_length(g_natives); i++) {
        NativeEntry *e = (NativeEntry *)array_get(g_natives, i);
        if (strcmp(e->name, name) == 0) return (int)i;
    }
    return -1;
}

static bool native_add_entry(const char *name, NativeFn fn, const char *sig, bool borrows_arguments,
                             bool returns_owned) {
    native_init();
    if (native_find(name) >= 0) return false;
    NativeEntry e = { name, sig, fn, borrows_arguments, returns_owned };
    array_push(g_natives, &e);
    return true;
}

bool native_add(const char *name, NativeFn fn, const char *sig) {
    return native_add_entry(name, fn, sig, false, false);
}

bool native_add_borrowing(const char *name, NativeFn fn, const char *sig, bool returns_owned) {
    return native_add_entry(name, fn, sig, true, returns_owned);
}

bool native_borrows_arguments(int id) {
    if (!g_natives || id < 0 || (size_t)id >= array_length(g_natives)) return false;
    return ((NativeEntry *)array_get(g_natives, (size_t)id))->borrows_arguments;
}

bool native_returns_owned(int id) {
    if (!g_natives || id < 0 || (size_t)id >= array_length(g_natives)) return false;
    return ((NativeEntry *)array_get(g_natives, (size_t)id))->returns_owned;
}

const char *native_name(int id) {
    if (!g_natives || id < 0 || (size_t)id >= array_length(g_natives)) return NULL;
    return ((NativeEntry *)array_get(g_natives, (size_t)id))->name;
}

const char *native_sig(int id) {
    if (!g_natives || id < 0 || (size_t)id >= array_length(g_natives)) return NULL;
    return ((NativeEntry *)array_get(g_natives, (size_t)id))->sig;
}

void native_call(int id, void *slots, void *result) {
    native_error(NULL);
    if (!g_natives || id < 0 || (size_t)id >= array_length(g_natives)) return;
    NativeEntry *e = (NativeEntry *)array_get(g_natives, (size_t)id);
    e->fn(slots, result);
}

static char g_native_error[512];
void native_error(const char *message) {
    if (message) snprintf(g_native_error, sizeof g_native_error, "%s", message);
    else g_native_error[0] = 0;
}
const char *native_last_error(void) { return g_native_error[0] ? g_native_error : NULL; }

/* ------------------------------------------------------------------ */
/* Built-in natives                                                   */
/* ------------------------------------------------------------------ */

/* Register the built-in natives the prelude depends on. Idempotent.
   Each domain file exposes a `*_register_natives()` hook; add new ones here. */
void native_register_std(void) {
    static bool registered;
    if (registered) return;
    registered = true;
    native_init();
    io_register_natives();
    net_register_natives();
    numbers_register_natives();
    strings_register_natives();
    memory_register_natives();
    terminal_register_natives();
    input_register_natives();
    random_register_natives();
    time_register_natives();
}

NativeCatalog native_catalog(void) {
    native_register_std();
    static NativeDecl *declarations;
    static size_t count;
    size_t length = array_length(g_natives);
    if (length != count) {
        NativeDecl *next = realloc(declarations, length * sizeof *next);
        if (!next) return (NativeCatalog){0};
        declarations = next; count = length;
        for (size_t i = 0; i < count; i++) {
            NativeEntry *entry = array_get(g_natives, i);
            declarations[i] = (NativeDecl){entry->name, entry->sig, entry->borrows_arguments, entry->returns_owned, 0};
        }
    }
    return (NativeCatalog){declarations, count};
}
static const char *host_invoke(const NativeBinding *binding, void *args, void *result);
static NativeBinding host_resolve(void *context, const NativeDecl *decl) {
    (void)context;
    int id = native_find(decl->name);
    if (id < 0 || decl->abi_hash) return (NativeBinding){0};
    NativeEntry *entry = array_get(g_natives, (size_t)id);
    if ((entry->sig == NULL) != (decl->signature == NULL) ||
        (entry->sig && strcmp(entry->sig, decl->signature)) ||
        entry->borrows_arguments != decl->borrows_arguments || entry->returns_owned != decl->returns_owned)
        return (NativeBinding){0};
    return (NativeBinding){NULL, entry->fn, host_invoke};
}
static const char *host_invoke(const NativeBinding *binding, void *args, void *result) {
    native_error(NULL); binding->function(args, result); return native_last_error();
}
const NativeHost *native_host(void) {
    native_register_std();
    static const NativeHost host = {NULL, host_resolve};
    return &host;
}

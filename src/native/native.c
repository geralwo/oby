#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <pthread.h>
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
#include "core/context.h"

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
static pthread_mutex_t registry_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_once_t standard_once = PTHREAD_ONCE_INIT;

typedef struct CatalogSnapshot {
    struct CatalogSnapshot *previous;
    size_t count;
    NativeDecl items[];
} CatalogSnapshot;
static CatalogSnapshot *catalog_snapshot;

static void init_unlocked(void) {
    if (!g_natives) {
        Arena *previous = ob_arena();
        ob_set_arena(NULL); /* the registry is process-owned, never arena-owned */
        g_natives = array_new(sizeof(NativeEntry));
        ob_set_arena(previous);
    }
}

void native_init(void) {
    pthread_mutex_lock(&registry_mutex);
    init_unlocked();
    pthread_mutex_unlock(&registry_mutex);
}

static int find_unlocked(const char *name) {
    if (!g_natives || !name) return -1;
    for (size_t i = 0; i < array_length(g_natives); i++) {
        NativeEntry *e = (NativeEntry *)array_get(g_natives, i);
        if (strcmp(e->name, name) == 0) return (int)i;
    }
    return -1;
}

int native_find(const char *name) {
    pthread_mutex_lock(&registry_mutex);
    int id = find_unlocked(name);
    pthread_mutex_unlock(&registry_mutex);
    return id;
}

static bool read_entry(int id, NativeEntry *entry) {
    pthread_mutex_lock(&registry_mutex);
    bool valid = g_natives && id >= 0 && (size_t)id < array_length(g_natives);
    if (valid) *entry = *(NativeEntry *)array_get(g_natives, (size_t)id);
    pthread_mutex_unlock(&registry_mutex);
    return valid;
}

static bool native_add_entry(const char *name, NativeFn fn, const char *sig, bool borrows_arguments,
                             bool returns_owned) {
    if (!name || !fn) return false;
    pthread_mutex_lock(&registry_mutex);
    init_unlocked();
    bool added = false;
    if (g_natives && find_unlocked(name) < 0) {
        char *owned_name = malloc(strlen(name) + 1);
        char *owned_sig = sig ? malloc(strlen(sig) + 1) : NULL;
        if (owned_name && (!sig || owned_sig)) {
            strcpy(owned_name, name);
            if (sig) strcpy(owned_sig, sig);
            NativeEntry entry = {owned_name, owned_sig, fn, borrows_arguments, returns_owned};
            added = array_push(g_natives, &entry) == 0;
        }
        if (!added) { free(owned_name); free(owned_sig); }
    }
    pthread_mutex_unlock(&registry_mutex);
    return added;
}

bool native_add(const char *name, NativeFn fn, const char *sig) {
    return native_add_entry(name, fn, sig, false, false);
}

bool native_add_borrowing(const char *name, NativeFn fn, const char *sig, bool returns_owned) {
    return native_add_entry(name, fn, sig, true, returns_owned);
}

bool native_borrows_arguments(int id) {
    NativeEntry entry;
    return read_entry(id, &entry) && entry.borrows_arguments;
}

bool native_returns_owned(int id) {
    NativeEntry entry;
    return read_entry(id, &entry) && entry.returns_owned;
}

const char *native_name(int id) {
    NativeEntry entry;
    return read_entry(id, &entry) ? entry.name : NULL;
}

const char *native_sig(int id) {
    NativeEntry entry;
    return read_entry(id, &entry) ? entry.sig : NULL;
}

void native_call(int id, void *slots, void *result) {
    native_error(NULL);
    NativeEntry entry;
    if (read_entry(id, &entry)) entry.fn(slots, result);
}

void native_error(const char *message) {
    char *g_native_error = runtime_context_current()->native_error;
    if (message) snprintf(g_native_error, sizeof runtime_context_current()->native_error, "%s", message);
    else g_native_error[0] = 0;
}
const char *native_last_error(void) {
    char *error = runtime_context_current()->native_error;
    return error[0] ? error : NULL;
}

/* ------------------------------------------------------------------ */
/* Built-in natives                                                   */
/* ------------------------------------------------------------------ */

/* Register the built-in natives the prelude depends on. Idempotent.
   Each domain file exposes a `*_register_natives()` hook; add new ones here. */
static void register_standard(void) {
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

void native_register_std(void) { pthread_once(&standard_once, register_standard); }

NativeCatalog native_catalog(void) {
    native_register_std();
    pthread_mutex_lock(&registry_mutex);
    size_t length = array_length(g_natives);
    if (!catalog_snapshot || length != catalog_snapshot->count) {
        CatalogSnapshot *next = length <= (SIZE_MAX - sizeof *next) / sizeof(NativeDecl)
            ? malloc(sizeof *next + length * sizeof(NativeDecl)) : NULL;
        if (!next) { pthread_mutex_unlock(&registry_mutex); return (NativeCatalog){0}; }
        next->previous = catalog_snapshot;
        next->count = length;
        for (size_t i = 0; i < length; i++) {
            NativeEntry *entry = array_get(g_natives, i);
            next->items[i] = (NativeDecl){entry->name, entry->sig, entry->borrows_arguments, entry->returns_owned, 0};
        }
        catalog_snapshot = next; /* published snapshots remain immutable and alive */
    }
    NativeCatalog catalog = {catalog_snapshot->items, catalog_snapshot->count};
    pthread_mutex_unlock(&registry_mutex);
    return catalog;
}
static const char *host_invoke(const NativeBinding *binding, void *args, void *result);
static NativeBinding host_resolve(void *context, const NativeDecl *decl) {
    (void)context;
    int id = native_find(decl->name);
    if (id < 0 || decl->abi_hash) return (NativeBinding){0};
    NativeEntry entry;
    if (!read_entry(id, &entry) || (entry.sig == NULL) != (decl->signature == NULL) ||
        (entry.sig && strcmp(entry.sig, decl->signature)) ||
        entry.borrows_arguments != decl->borrows_arguments || entry.returns_owned != decl->returns_owned)
        return (NativeBinding){0};
    return (NativeBinding){NULL, entry.fn, host_invoke};
}
static const char *host_invoke(const NativeBinding *binding, void *args, void *result) {
    native_error(NULL); binding->function(args, result); return native_last_error();
}
const NativeHost *native_host(void) {
    native_register_std();
    static const NativeHost host = {NULL, host_resolve};
    return &host;
}

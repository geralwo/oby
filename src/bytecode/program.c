#include <stdlib.h>
#include <stdatomic.h>
#include <string.h>
#include "bytecode/program.h"

struct BytecodeStorage {
    _Atomic size_t refs;
    Function **functions;
    size_t count;
    size_t global_size;
    DropSchema *schema;
    NativeImports *imports;
};

BytecodeStorage *bytecode_storage_create(Function *const *functions, size_t count,
                                         size_t global_size, DropSchema *schema, NativeImports *imports) {
    if (!functions || !count || count > SIZE_MAX / sizeof *functions) return NULL;
    for (size_t i = 0; i < count; i++) {
        if (!functions[i] || functions[i]->storage || functions[i]->schema != schema ||
            functions[i]->imports != imports) return NULL;
        for (size_t j = 0; j < i; j++) if (functions[i] == functions[j]) return NULL;
    }
    BytecodeStorage *storage = malloc(sizeof *storage);
    if (!storage) return NULL;
    storage->functions = malloc(count * sizeof *storage->functions);
    if (!storage->functions) { free(storage); return NULL; }
    memcpy(storage->functions, functions, count * sizeof *functions);
    atomic_init(&storage->refs, 1);
    storage->count = count;
    storage->global_size = global_size;
    storage->schema = schema;
    storage->imports = imports;
    for (size_t i = 0; i < count; i++) functions[i]->storage = storage;
    return storage;
}

BytecodeStorage *bytecode_storage_retain(BytecodeStorage *storage) {
    if (storage) atomic_fetch_add_explicit(&storage->refs, 1, memory_order_relaxed);
    return storage;
}

void bytecode_storage_release(BytecodeStorage *storage) {
    if (!storage || atomic_fetch_sub_explicit(&storage->refs, 1, memory_order_acq_rel) != 1) return;
    for (size_t i = 0; i < storage->count; i++) {
        Function *fn = storage->functions[i];
        function_free(fn);
        ob_free((Obj *)fn);
    }
    free(storage->functions);
    drop_schema_release(storage->schema);
    native_imports_free(storage->imports);
    free(storage);
}

bool bytecode_storage_contains(const BytecodeStorage *storage, const Function *function) {
    if (!storage) return false;
    for (size_t i = 0; i < storage->count; i++)
        if (storage->functions[i] == function) return true;
    return false;
}

size_t bytecode_storage_global_size(const BytecodeStorage *storage) { return storage ? storage->global_size : 0; }
bool bytecode_storage_owns_constant(const BytecodeStorage *storage, const Obj *value) {
    if (!storage || !value) return false;
    for (size_t i = 0; i < storage->count; i++)
        for (size_t j = 0; j < storage->functions[i]->const_count; j++) {
            Const c = storage->functions[i]->consts[j];
            if (c.kind == CONST_STRING && (Obj *)c.as.str == value) return true;
        }
    return false;
}

void bytecode_program_free(BytecodeProgram *p) {
    if (!p) return;
    if (p->storage) {
        bytecode_storage_release(p->storage);
    } else {
        for (size_t i = 0; i < array_length(p->functions); i++) {
            Function *fn = *(Function **)array_get(p->functions, i);
            function_free(fn);
            ob_free((Obj *)fn);
        }
        drop_schema_release(p->schema);
        native_imports_free(p->imports);
    }
    array_destroy(p->functions);
    free(p);
}

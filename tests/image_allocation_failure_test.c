#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include "bytecode/image.h"
void *__real_malloc(size_t size);
void *__real_calloc(size_t count, size_t size);
void *__real_realloc(void *pointer, size_t size);
static size_t fail_at = SIZE_MAX, calls;
static bool fails(void) { return fail_at != SIZE_MAX && calls++ == fail_at; }
void *__wrap_malloc(size_t size) { return fails() ? NULL : __real_malloc(size); }
void *__wrap_calloc(size_t count, size_t size) { return fails() ? NULL : __real_calloc(count, size); }
void *__wrap_realloc(void *p, size_t size) { return fails() ? NULL : __real_realloc(p, size); }
int main(void) {
    Function *entry = function_new("loader allocation test");
    if (!entry) return 1;
    function_emit(entry, INSTR_ABC(OP_HALT, 0, 0, 0));
    function_add_const(entry, const_string(string_new("constant")));
    function_add_const(entry, const_func(entry));
    entry->param_count = 1; entry->parameter_bytes = 4; entry->frame_size = 4;
    entry->up_count = 1; entry->up_total = 4;
    entry->up_off = calloc(1, sizeof *entry->up_off);
    entry->up_size = malloc(sizeof *entry->up_size);
    entry->concurrency.checked = true;
    entry->concurrency.parameters = calloc(1, sizeof(FunctionParameter));
    entry->concurrency.captures = calloc(1, sizeof(FunctionCapture));
    entry->concurrency.globals = malloc(sizeof(FunctionDependency));
    if (!entry->up_off || !entry->up_size || !entry->concurrency.parameters ||
        !entry->concurrency.captures || !entry->concurrency.globals) return 1;
    entry->up_size[0] = 4;
    entry->concurrency.parameters[0].size = 4;
    entry->concurrency.parameters[0].drop = DROP_NONE;
    entry->concurrency.parameters[0].borrow_drop = DROP_NONE;
    entry->concurrency.captures[0].drop = DROP_NONE;
    entry->concurrency.globals[0] = (FunctionDependency){0, entry};
    entry->concurrency.global_count = 1;
    NativeDecl declaration = {"independent", "(String) -> void", true, false, 0};
    NativeCatalog catalog = {&declaration, 1};
    entry->imports = native_imports_copy(&catalog);
    if (!entry->imports || !native_imports_require(entry->imports, "fixture", "1.0.0", "native/fixture/1.0.0/package.json")) return 1;
    entry->schema = drop_schema_new();
    uint32_t type = drop_schema_add(entry->schema, OBJ_OBJECT);
    if (!entry->imports || type == DROP_NONE) return 1;
    char *name = malloc(5);
    if (!name) return 1;
    memcpy(name, "Root", 5);
    entry->schema->types[type].name = name;
    entry->schema->types[type].fields = malloc(sizeof(DropField));
    if (!entry->schema->types[type].fields) return 1;
    entry->schema->types[type].fields[0] = (DropField){0, type};
    entry->schema->types[type].field_count = 1;
    size_t size;
    unsigned char *bytes = image_write(&entry, 1, 0, 8, &size);
    if (!bytes) return 1;
    native_imports_free(entry->imports);
    drop_schema_release(entry->schema);
    function_free(entry); ob_free((Obj *)entry);
    size_t refused = 0;
    for (size_t i = 0; i < 64; i++) {
        Image image;
        calls = 0; fail_at = i;
        bool loaded = image_load(bytes, size, &image);
        fail_at = SIZE_MAX;
        if (!loaded) { refused++; continue; }
        bool valid = image.entry->consts[1].as.fn == image.entry &&
            image.entry->concurrency.checked && image.entry->concurrency.parameters[0].size == 4 &&
            image.entry->concurrency.captures[0].transfer == 0 && image.entry->concurrency.global_count == 1 &&
            image.entry->concurrency.globals[0].function == image.entry &&
            !strcmp(string_data(image.entry->consts[0].as.str), "constant") &&
            drop_schema_find(image.schema, "Root") == 0 && image.imports->count == 1 &&
            !strcmp(image.imports->items[0].signature, "(String) -> void") &&
            image.imports->requirement_count == 1 &&
            !strcmp(image.imports->requirements[0].id, "fixture") &&
            !strcmp(image.imports->requirements[0].version, "1.0.0") &&
            !strcmp(image.imports->requirements[0].manifest, "native/fixture/1.0.0/package.json");
        image_free(&image);
        if (!valid) return 1;
    }
    free(bytes);
    if (!refused || refused == 64) return 1;
    puts("artifact loading cleans up partial functions, fixups, schemas and imports on allocation failure");
    return 0;
}

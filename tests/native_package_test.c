#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "compiler/frontend.h"
#include "backend/bytecode.h"
#include "bytecode/image.h"
#include "vm/vm.h"
#include "native/native.h"
#include "native/package.h"
#include "core/string.h"
#include "util.h"
#include "fixtures/native_sdk/fixture.h"
extern const ObyNativePackageV1 *fixture_package_v1(void);
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "line %d: %s\n", __LINE__, #c); return 1; } } while (0)
typedef struct { NativeHost package, standard; } Combined;
static NativeBinding combined_resolve(void *context, const NativeDecl *decl) {
    Combined *combined = context;
    NativeBinding binding = combined->package.resolve(combined->package.context, decl);
    return binding.invoke ? binding : combined->standard.resolve(combined->standard.context, decl);
}
static NativeBinding package_binding(NativePackageInstance *instance, const char *name) {
    NativeCatalog catalog = native_package_catalog(instance);
    int id = native_catalog_find(&catalog, name);
    const NativeHost *host = native_package_host(instance);
    return id < 0 ? (NativeBinding){0} : host->resolve(host->context, &catalog.items[id]);
}
static FixtureStats stats(NativePackageInstance *instance) {
    NativeBinding binding = package_binding(instance, "fixture_stats");
    FixtureStats value = {0};
    if (!binding.invoke || binding.invoke(&binding, NULL, &value)) value.live = -1;
    return value;
}
static const char *partial_open(const ObyHostServicesV1 *services, void **state) {
    (void)services; *state = fixture_session_create();
    return *state ? fixture_failure(*state) : "cannot create partial state";
}
static int fail_string_creation;
static const char *string_create_fault(void *context, const char *bytes, size_t size, void **value) {
    (void)context;
    *value = NULL;
    if (fail_string_creation == 2) {
        const ObyHostServicesV1 *base = native_package_services();
        const char *error = base->string_create(base->context, bytes, size, value);
        if (error) return error;
    }
    return "injected String conversion failure";
}
static int vm_conversion_failure(NativePackageInstance *instance, NativeCatalog standard) {
    const char source_text[] = "use \"bindings.oby\"\n"
        "run := () { prefix := \"temporary \" + \"prefix\"; text := make_label(prefix, 7) }\nrun()\n";
    NativeCatalog package = native_package_catalog(instance);
    NativeDecl *declarations = malloc((standard.count + package.count) * sizeof *declarations);
    char *source = malloc(sizeof source_text);
    if (!declarations || !source) { free(declarations); free(source); return 0; }
    memcpy(source, source_text, sizeof source_text);
    memcpy(declarations, standard.items, standard.count * sizeof *declarations);
    memcpy(declarations + standard.count, package.items, package.count * sizeof *declarations);
    Frontend frontend;
    frontend_init(&frontend); frontend.natives = (NativeCatalog){declarations, standard.count + package.count};
    if (!frontend_run(&frontend, "tests/fixtures/native_sdk/conversion_failure.oby", source)) {
        frontend_free(&frontend); free(declarations); return 0;
    }
    BytecodeProgram *program = bytecode_generate(&frontend.sema, &frontend.arena);
    frontend_free(&frontend); free(declarations);
    if (!program) return 0;
    Combined combined = {*native_package_host(instance), *native_host()};
    NativeHost host = {&combined, combined_resolve};
    VM vm; vm_init(&vm, program->global_size, &host);
    int status = vm_run(&vm, program->main);
    vm_free(&vm); bytecode_program_free(program);
    return status != 0;
}
int main(void) {
    char error[512];
    const ObyNativePackageV1 *descriptor = fixture_package_v1();
    const ObyHostServicesV1 *services = native_package_services();
    NativePackageInstance *a = native_package_create(descriptor, services, error, sizeof error);
    NativePackageInstance *b = native_package_create(descriptor, services, error, sizeof error);
    CHECK(a && b && fixture_sessions_alive() == 2);
    NativeCatalog standard = native_catalog(), package = native_package_catalog(a);
    CHECK(package.count == descriptor->export_count && package.items[0].abi_hash);
    NativeDecl *declarations = malloc((standard.count + package.count) * sizeof *declarations);
    CHECK(declarations);
    memcpy(declarations, standard.items, standard.count * sizeof *declarations);
    memcpy(declarations + standard.count, package.items, package.count * sizeof *declarations);
    NativeCatalog merged = {declarations, standard.count + package.count};
    Frontend frontend;
    frontend_init(&frontend); frontend.natives = merged;
    char *source = read_file("tests/fixtures/native_sdk/example.oby");
    CHECK(source && frontend_run(&frontend, "tests/fixtures/native_sdk/example.oby", source));
    BytecodeProgram *program = bytecode_generate(&frontend.sema, &frontend.arena);
    CHECK(program);
    frontend_free(&frontend);
    Combined combined_a = {*native_package_host(a), *native_host()};
    Combined combined_b = {*native_package_host(b), *native_host()};
    NativeHost host_a = {&combined_a, combined_resolve}, host_b = {&combined_b, combined_resolve};
    VM first, second;
    vm_init(&first, program->global_size, &host_a);
    vm_init(&second, program->global_size, &host_b);
    CHECK(vm_run(&first, program->main) == 0);
    CHECK(stats(a).created == 1 && stats(b).created == 0);
    CHECK(vm_run(&second, program->main) == 0);
    CHECK(stats(b).created == 1 && stats(a).created == 1);
    vm_free(&first); vm_free(&second);
    /* An edited declaration with the same names/signature fails at checking. */
    char bad_source[] = "FixturePoint := struct { double id; double weight }\n"
        "shift := extern fixture_shift(FixturePoint point, int delta) -> FixturePoint\n";
    char *bad = malloc(sizeof bad_source); CHECK(bad); memcpy(bad, bad_source, sizeof bad_source);
    frontend_init(&frontend); frontend.natives = merged; diag_set_capture(&frontend.diag, true);
    CHECK(!frontend_run(&frontend, "bad_layout.oby", bad));
    CHECK(frontend.diag.error_count > 0); frontend_free(&frontend);
    free(declarations);
    /* Runtime rejects a layout mismatch independently, before any program call. */
    NativeDecl altered = package.items[0]; altered.abi_hash ^= 1;
    CHECK(!native_package_host(a)->resolve(native_package_host(a)->context, &altered).invoke);
    altered = package.items[0]; altered.name = "fixture_missing";
    CHECK(!native_package_host(a)->resolve(native_package_host(a)->context, &altered).invoke);
    altered = package.items[0]; altered.borrows_arguments = !altered.borrows_arguments;
    CHECK(!native_package_host(a)->resolve(native_package_host(a)->context, &altered).invoke);
    size_t package_import = 0;
    while (package_import < program->main->imports->count &&
        !program->main->imports->items[package_import].abi_hash) package_import++;
    CHECK(package_import < program->main->imports->count);
    NativeDecl *import = &program->main->imports->items[package_import];
    uint64_t saved_hash = import->abi_hash; import->abi_hash ^= 1;
    vm_init(&first, program->global_size, &host_a);
    CHECK(vm_run(&first, program->main) != 0);
    vm_free(&first); import->abi_hash = saved_hash;
    CHECK(stats(a).created == 1);
    size_t length;
    unsigned char *bytes = image_write((Function **)array_data(program->functions),
        array_length(program->functions), 0, program->global_size, &length);
    CHECK(bytes); bytecode_program_free(program);
    CHECK(image_run(bytes, length, &host_b) == 0); free(bytes);
    CHECK(stats(a).created == 1 && stats(b).created == 2);
    /* A package-generated error uses instance-owned storage, not a global VM. */
    NativeBinding failure = package_binding(a, "fixture_fail");
    const char *message = failure.invoke(&failure, NULL, NULL);
    CHECK(message && strstr(message, "after 1 creates"));
    CHECK(stats(b).created == 2 && strstr(message, "after 1 creates"));
    /* Wrong SDK/target/services/duplicate declarations fail without opening state. */
    ObyNativePackageV1 invalid = *descriptor; invalid.version++;
    CHECK(!native_package_create(&invalid, services, error, sizeof error) && error[0]);
    invalid = *descriptor; invalid.pointer_size++;
    CHECK(!native_package_create(&invalid, services, error, sizeof error));
    ObyHostServicesV1 missing = *services; missing.string_create = NULL;
    CHECK(!native_package_create(descriptor, &missing, error, sizeof error));
    missing = *services; missing.version++;
    CHECK(!native_package_create(descriptor, &missing, error, sizeof error));
    missing = *services; missing.size = 0;
    CHECK(!native_package_create(descriptor, &missing, error, sizeof error));
    invalid = *descriptor; invalid.open = partial_open;
    CHECK(!native_package_create(&invalid, services, error, sizeof error));
    CHECK(strstr(error, "fixture deliberate failure") && fixture_sessions_alive() == 2);
    ObyNativeExportV1 duplicates[2] = {descriptor->exports[0], descriptor->exports[0]};
    invalid = *descriptor; invalid.exports = duplicates; invalid.export_count = 2;
    CHECK(!native_package_create(&invalid, services, error, sizeof error));
    CHECK(fixture_sessions_alive() == 2);
    NativeAbiType recursive = {NATIVE_ABI_REFERENCE, sizeof(void *), _Alignof(void *), NULL, 0, NULL};
    recursive.element = &recursive;
    NativeAbiFunction bad_abi = {0, NULL, &recursive};
    CHECK(native_abi_hash(&bad_abi) == 0);
    ObyNativeExportV1 invalid_export = descriptor->exports[0]; invalid_export.abi = &bad_abi;
    invalid = *descriptor; invalid.exports = &invalid_export; invalid.export_count = 1;
    CHECK(!native_package_create(&invalid, services, error, sizeof error));
    CHECK(fixture_sessions_alive() == 2);
    /* Conversion failures release both C text and unfinished Oby results. */
    ObyHostServicesV1 faulty = *services; faulty.string_create = string_create_fault;
    NativePackageInstance *fault = native_package_create(descriptor, &faulty, error, sizeof error);
    CHECK(fault);
    String *text = string_new("failure"); CHECK(text);
    struct { void *text; int32_t number; } arguments = {text, 3};
    for (fail_string_creation = 1; fail_string_creation <= 2; fail_string_creation++) {
        NativeBinding label = package_binding(fault, "fixture_label");
        void *output = NULL;
        CHECK(label.invoke(&label, &arguments, &output) && output == NULL);
    }
    CHECK(stats(fault).strings_created == 2 && stats(fault).strings_freed == 2);
    fail_string_creation = 1;
    CHECK(vm_conversion_failure(fault, standard));
    fail_string_creation = 2;
    CHECK(vm_conversion_failure(fault, standard));
    CHECK(stats(fault).strings_created == 4 && stats(fault).strings_freed == 4);
    string_free(text);
    String *nul = string_new_len("a\0b", 3); CHECK(nul);
    arguments.text = nul;
    NativeBinding label = package_binding(a, "fixture_label");
    void *output = NULL;
    CHECK(strstr(label.invoke(&label, &arguments, &output), "embedded NUL"));
    NativeBinding invert = package_binding(a, "fixture_invert");
    void *view = &nul->view;
    CHECK(strstr(invert.invoke(&invert, &view, &output), "read-only"));
    string_free(nul);
    native_package_destroy(fault);
    native_package_destroy(a); native_package_destroy(b);
    CHECK(fixture_sessions_alive() == 0);
    puts("native package SDK: independent C library, per-instance state, checked ABI, strings/buffers/handles and image reload");
    return 0;
}

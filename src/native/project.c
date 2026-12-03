#define _XOPEN_SOURCE 700
#include <ctype.h>
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "native/project.h"
#include "native/foreign.h"
#include "native/library.h"
#include "native/native.h"
#include "util.h"
#include "json.h" /* Manifest tooling only; language Json remains implemented in Oby. */

typedef struct {
    char *path, *directory, *id, *version, *adapter, *source;
    unsigned char *text;
    size_t text_size;
    char **files;
    size_t file_count;
    NativeDecl *exports;
    size_t export_count;
    bool embedded;
    void *library;
    NativePackageInstance *instance;
    NativeForeign *foreign;
} Package;
struct NativeProject {
    char *path;
    Package **packages;
    size_t count;
    NativeCatalog catalog;
    NativeHost host;
};
typedef struct json_value_s Json;
static bool fail(char *error, size_t capacity, const char *format, ...) {
    if (error && capacity) { va_list args; va_start(args, format); vsnprintf(error, capacity, format, args); va_end(args); }
    return false;
}
static char *copy(const char *text) { return text ? strdup(text) : NULL; }
static char *join(const char *directory, const char *name) {
    if (!directory || !name) return NULL;
    size_t a = strlen(directory), b = strlen(name);
    if (a > 16000 || b > 16000 - a) return NULL;
    char *path = malloc(a + b + 2);
    if (path) { memcpy(path, directory, a); path[a] = '/'; memcpy(path + a + 1, name, b + 1); }
    return path;
}
static char *absolute(const char *path) {
    if (!path) return NULL;
    char *resolved = realpath(path, NULL);
    if (resolved) return resolved;
    if (path[0] == '/') return copy(path);
    char *directory = getcwd(NULL, 0);
    char *out = directory ? join(directory, path) : NULL;
    free(directory); return out;
}
static char *parent(const char *path) {
    char *out = copy(path);
    if (!out) return NULL;
    char *slash = strrchr(out, '/');
    if (!slash) { free(out); return copy("."); }
    if (slash == out) slash[1] = 0; else *slash = 0;
    return out;
}
static bool relative_file(const char *path) {
    if (!path || !path[0] || path[0] == '/' || strlen(path) > 4096 || strchr(path, '\\') || strchr(path, ':')) return false;
    const char *component = path;
    for (const char *p = path;; p++) if (*p == '/' || !*p) {
        size_t n = (size_t)(p - component);
        if (!n || (n == 1 && component[0] == '.') || (n == 2 && component[0] == '.' && component[1] == '.')) return false;
        if (!*p) return true;
        component = p + 1;
    }
}
static bool identifier(const char *value, bool version) {
    if (!value || !value[0] || value[0] == '.' || strlen(value) > 128) return false;
    for (const unsigned char *p = (const unsigned char *)value; *p; p++)
        if (!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') ||
              (*p >= '0' && *p <= '9') || *p == '_' || *p == '-' || (version && *p == '.'))) return false;
    return true;
}
static Json *member(Json *value, const char *name) {
    struct json_object_s *object = value ? json_value_as_object(value) : NULL;
    Json *result = NULL;
    if (!object) return NULL;
    for (struct json_object_element_s *e = object->start; e; e = e->next)
        if (!strcmp(e->name->string, name)) { if (result) return NULL; result = e->value; }
    return result;
}
static const char *text(Json *value) {
    struct json_string_s *string = value ? json_value_as_string(value) : NULL;
    return string && strlen(string->string) == string->string_size ? string->string : NULL;
}
static struct json_array_s *array(Json *value) { return value ? json_value_as_array(value) : NULL; }
static bool boolean(Json *value, bool *out) {
    if (!value || (value->type != json_type_true && value->type != json_type_false)) return false;
    *out = value->type == json_type_true; return true;
}
static bool one(Json *value) {
    struct json_number_s *number = value ? json_value_as_number(value) : NULL;
    return number && !strcmp(number->number, "1");
}
static Json *parse_json_data(const char *path, const unsigned char *bytes, size_t size, char *error, size_t capacity) {
    if (size > 8 * 1024 * 1024) { fail(error, capacity, "native manifest '%s' exceeds 8 MiB", path); return NULL; }
    unsigned depth = 0; bool string = false;
    for (size_t i = 0; i < size; i++) {
        unsigned char c = bytes[i];
        if (string) { if (c == '\\') i++; else if (c == '"') string = false; }
        else if (c == '"') string = true;
        else if (c == '{' || c == '[') { if (++depth > 64) { fail(error, capacity, "native manifest nesting exceeds 64: %s", path); return NULL; } }
        else if ((c == '}' || c == ']') && depth) depth--;
    }
    Json *json = json_parse(bytes, size);
    if (!json || !json_value_as_object(json)) { free(json); fail(error, capacity, "invalid native manifest JSON: %s", path); return NULL; }
    return json;
}
static Json *read_json(const char *path, unsigned char **bytes, size_t *size, char *error, size_t capacity) {
    *bytes = read_file_sized(path, size);
    if (!*bytes) { fail(error, capacity, "cannot read native manifest '%s'", path); return NULL; }
    return parse_json_data(path, *bytes, *size, error, capacity);
}
static void package_free(Package *package) {
    if (!package) return;
    native_package_destroy(package->instance);
    native_library_close(package->library);
    if (!package->foreign) for (size_t i = 0; i < package->export_count; i++) {
        free((char *)package->exports[i].name); free((char *)package->exports[i].signature);
    }
    for (size_t i = 0; i < package->file_count; i++) free(package->files[i]);
    free(package->files);
    if (!package->foreign) free(package->exports);
    native_foreign_free(package->foreign); free(package->text);
    free(package->id); free(package->version); free(package->adapter); free(package->source);
    free(package->path); free(package->directory); free(package);
}
static Package *read_package(const char *path, const char *embedded, char *error, size_t capacity) {
    Package *package = calloc(1, sizeof *package);
    if (!package) { fail(error, capacity, "out of memory reading native package"); return NULL; }
    package->path = absolute(path); package->directory = package->path ? parent(package->path) : NULL;
    if (!package->path || !package->directory) {
        fail(error, capacity, "cannot allocate native package path"); package_free(package); return NULL;
    }
    Json *json;
    package->embedded = embedded != NULL;
    if (embedded) {
        package->text_size = strlen(embedded);
        if (package->text_size > 8 * 1024 * 1024) {
            fail(error, capacity, "embedded C declaration data exceeds 8 MiB"); package_free(package); return NULL;
        }
        package->text = (unsigned char *)copy(embedded);
        json = package->text ? parse_json_data(path, package->text, package->text_size, error, capacity) : NULL;
        if (!json) fail(error, capacity, "invalid embedded C declaration data");
    } else json = read_json(package->path, &package->text, &package->text_size, error, capacity);
    if (!json) { package_free(package); return NULL; }
    const char *id = text(member(json, "id")), *version = text(member(json, "version"));
    const char *target = text(member(json, "target")), *adapter = text(member(json, "adapter"));
    const char *source = text(member(json, "source"));
    const char *backend = text(member(json, "backend"));
    bool foreign = backend && !strcmp(backend, "libffi");
    if (foreign) adapter = text(member(json, "library"));
    struct json_array_s *exports = array(member(json, "exports"));
    struct json_array_s *files = array(member(json, "files"));
    bool ok = one(member(json, "schema")) && one(member(json, "sdk")) && identifier(id, false) &&
        identifier(version, true) && target && relative_file(adapter) && relative_file(source) &&
        exports && exports->length && exports->length <= 8192 && files && files->length <= 128 &&
        (!member(json, "backend") || (backend && (!strcmp(backend, "sdk") || foreign)));
    if (!ok) fail(error, capacity, "invalid native package fields in '%s' (schema/sdk/id/version/target/source/adapter/files/exports)", path);
    if (ok && strcmp(target, native_library_target())) ok = fail(error, capacity,
        "native package '%s' target mismatch: required %s, manifest has %s", id, native_library_target(), target);
    if (ok) {
        package->id = copy(id); package->version = copy(version);
        package->source = copy(source); package->adapter = copy(adapter);
        if (foreign) {
            package->foreign = native_foreign_read(member(json, "types"), member(json, "exports"), error, capacity);
            NativeCatalog declarations = native_foreign_catalog(package->foreign);
            package->exports = (NativeDecl *)declarations.items; package->export_count = declarations.count;
        } else package->exports = calloc(exports->length, sizeof *package->exports);
        package->files = files->length ? calloc(files->length, sizeof *package->files) : NULL;
        ok = package->id && package->version && package->source && package->adapter && package->directory &&
            package->exports && (!files->length || package->files);
        if (!ok && !(foreign && error && capacity && error[0])) fail(error, capacity, "out of memory reading native package '%s'", path);
    }
    if (ok && !foreign) for (struct json_array_element_s *e = exports->start; e; e = e->next) {
        const char *name = text(member(e->value, "name")), *signature = text(member(e->value, "signature"));
        const char *hash = text(member(e->value, "abi_hash"));
        bool borrows = false, owned = false;
        ok = name && name[0] && signature && signature[0] && hash && strlen(hash) == 16 &&
            strspn(hash, "0123456789abcdefABCDEF") == 16 &&
            boolean(member(e->value, "borrows_arguments"), &borrows) && boolean(member(e->value, "returns_owned"), &owned);
        if (!ok) { fail(error, capacity, "invalid native export in '%s'", path); break; }
        NativeDecl *d = &package->exports[package->export_count++];
        d->name = copy(name); d->signature = copy(signature); d->abi_hash = strtoull(hash, NULL, 16);
        d->borrows_arguments = borrows; d->returns_owned = owned;
        if (!d->name || !d->signature || !d->abi_hash) { ok = fail(error, capacity, "invalid or unallocated native export '%s'", name); break; }
    }
    if (ok) for (struct json_array_element_s *e = files->start; e; e = e->next) {
        const char *file = text(e->value);
        if (!relative_file(file) || !strcmp(file, "package.json")) { ok = fail(error, capacity, "invalid runtime file in '%s'", path); break; }
        package->files[package->file_count] = copy(file);
        if (!package->files[package->file_count]) { ok = fail(error, capacity, "out of memory copying runtime file"); break; }
        package->file_count++;
    }
    free(json);
    if (!ok) { package_free(package); return NULL; }
    return package;
}
static bool add_package_data(NativeProject *project, const char *path, const char *embedded, char *error, size_t capacity) {
    if (project->count >= 128) return fail(error, capacity, "too many native packages");
    Package *package = read_package(path, embedded, error, capacity);
    if (!package) return false;
    for (size_t i = 0; i < project->count; i++) if (!strcmp(package->id, project->packages[i]->id)) {
        fail(error, capacity, "duplicate native package ID '%s'", package->id); package_free(package); return false;
    }
    Package **next = realloc(project->packages, (project->count + 1) * sizeof *next);
    if (!next) { package_free(package); return fail(error, capacity, "out of memory adding native package"); }
    project->packages = next; project->packages[project->count++] = package;
    return true;
}
static bool add_package(NativeProject *project, const char *path, char *error, size_t capacity) {
    return add_package_data(project, path, NULL, error, capacity);
}
static NativeBinding resolve(void *context, const NativeDecl *declaration) {
    NativeProject *project = context;
    for (size_t i = 0; i < project->count; i++) if (project->packages[i]->instance || project->packages[i]->foreign) {
        const NativeHost *host = project->packages[i]->foreign ? native_foreign_host(project->packages[i]->foreign) : native_package_host(project->packages[i]->instance);
        NativeBinding binding = host->resolve(host->context, declaration);
        if (binding.invoke) return binding;
    }
    const NativeHost *standard = native_host();
    return standard->resolve(standard->context, declaration);
}
static bool catalog(NativeProject *project, char *error, size_t capacity) {
    NativeCatalog standard = native_catalog();
    size_t count = standard.count;
    for (size_t i = 0; i < project->count; i++) count += project->packages[i]->export_count;
    NativeDecl *all = count ? calloc(count, sizeof *all) : NULL;
    if (count && !all) return fail(error, capacity, "out of memory merging native declarations");
    if (standard.count) memcpy(all, standard.items, standard.count * sizeof *all);
    size_t used = standard.count;
    for (size_t i = 0; i < project->count; i++) for (size_t j = 0; j < project->packages[i]->export_count; j++) {
        NativeDecl d = project->packages[i]->exports[j];
        for (size_t k = 0; k < used; k++) if (!strcmp(all[k].name, d.name)) {
            free(all); return fail(error, capacity, "duplicate native export '%s' in package '%s'", d.name, project->packages[i]->id);
        }
        all[used++] = d;
    }
    free((void *)project->catalog.items);
    project->catalog = (NativeCatalog){all, count}; project->host = (NativeHost){project, resolve};
    return true;
}
NativeProject *native_project_read(const char *entry, const char *override, char *error, size_t capacity) {
    if (error && capacity) error[0] = 0;
    NativeProject *project = calloc(1, sizeof *project);
    if (!project) { fail(error, capacity, "out of memory reading native project"); return NULL; }
    bool discovered = true;
    if (override) project->path = absolute(override);
    else {
        char *path = absolute(entry ? entry : ".");
        char *directory = path ? parent(path) : NULL; free(path);
        if (!directory) discovered = fail(error, capacity, "cannot resolve native project search directory");
        while (directory) {
            char *candidate = join(directory, "oby.project.json");
            struct stat info;
            if (!candidate) { discovered = fail(error, capacity, "cannot allocate native project search path"); break; }
            if (!stat(candidate, &info)) { project->path = candidate; break; }
            if (errno != ENOENT && errno != ENOTDIR) {
                discovered = fail(error, capacity, "cannot inspect native project manifest %s", candidate); free(candidate); break;
            }
            free(candidate);
            if (!strcmp(directory, "/") || !strcmp(directory, ".")) break;
            char *up = parent(directory); free(directory); directory = up;
            if (!directory) discovered = fail(error, capacity, "cannot allocate native project search directory");
        }
        free(directory);
    }
    if (!discovered) { native_project_free(project); return NULL; }
    if (override && !project->path) { fail(error, capacity, "cannot resolve project '%s'", override); native_project_free(project); return NULL; }
    if (project->path) {
        unsigned char *bytes = NULL; size_t size = 0;
        Json *json = read_json(project->path, &bytes, &size, error, capacity);
        struct json_array_s *packages = json ? array(member(json, "native_packages")) : NULL;
        bool ok = json && one(member(json, "schema")) && packages && packages->length <= 128;
        if (json && !ok) fail(error, capacity, "invalid project schema/native_packages in '%s'", project->path);
        char *directory = parent(project->path);
        if (ok && !directory) ok = fail(error, capacity, "cannot allocate native project directory");
        if (ok) for (struct json_array_element_s *e = packages->start; e; e = e->next) {
            const char *name = text(e->value);
            char *path = name ? (name[0] == '/' ? copy(name) : join(directory, name)) : NULL;
            ok = path && add_package(project, path, error, capacity); free(path);
            if (!ok) { if (error && capacity && !error[0]) fail(error, capacity, "invalid package path in '%s'", project->path); break; }
        }
        free(directory); free(json); free(bytes);
        if (!ok) { native_project_free(project); return NULL; }
    }
    if (!catalog(project, error, capacity)) { native_project_free(project); return NULL; }
    return project;
}
NativeCatalog native_project_catalog(const NativeProject *project) { return project ? project->catalog : (NativeCatalog){0}; }
const NativeHost *native_project_host(const NativeProject *project) { return project ? &project->host : NULL; }
static bool package_used(const Package *package, const NativeImports *imports) {
    for (size_t i = 0; imports && i < imports->count; i++)
        for (size_t j = 0; j < package->export_count; j++)
            if (!strcmp(imports->items[i].name, package->exports[j].name)) return true;
    return false;
}
static char *portable_manifest(const Package *package) {
    size_t size = strlen(package->id) + strlen(package->version) + 32;
    char *out = malloc(size);
    if (out) snprintf(out, size, "native/%s/%s/package.json", package->id, package->version);
    return out;
}
bool native_project_attach(const NativeProject *project, NativeImports *imports, char *error, size_t capacity) {
    for (size_t i = 0; i < project->count; i++) if (package_used(project->packages[i], imports)) {
        Package *package = project->packages[i]; char *path = portable_manifest(package);
        bool ok = path && native_imports_require(imports, package->id, package->version, path); free(path);
        if (!ok) return fail(error, capacity, "cannot record native requirement '%s'", package->id);
    }
    return true;
}
bool native_project_add_inline(NativeProject *project, const char *source,
    const char *metadata, NativeImports *imports, char *error, size_t capacity) {
    if (!add_package_data(project, source, metadata, error, capacity)) return false;
    Package *package = project->packages[project->count - 1];
    char *path = portable_manifest(package);
    bool ok = path && native_imports_require(imports, package->id, package->version, path);
    free(path);
    if (!ok) return fail(error, capacity, "cannot record inline C library requirement");
    NativeRequirement *requirement = &imports->requirements[imports->requirement_count - 1];
    requirement->metadata = copy(metadata);
    if (!requirement->metadata) return fail(error, capacity, "cannot copy inline C library declaration data");
    return catalog(project, error, capacity);
}
NativeProject *native_project_for_image(const NativeImports *imports, const char *artifact,
    const char *override, char *error, size_t capacity) {
    NativeProject *project = override ? native_project_read(artifact, override, error, capacity) : calloc(1, sizeof *project);
    if (!project) { if (!override) fail(error, capacity, "out of memory reading artifact dependencies"); return NULL; }
    char *path = absolute(artifact), *directory = path ? parent(path) : NULL; free(path);
    bool ok = directory != NULL;
    if (!ok) fail(error, capacity, "cannot resolve artifact directory");
    for (size_t i = 0; ok && imports && i < imports->requirement_count; i++) {
        const NativeRequirement *r = &imports->requirements[i];
        if (!identifier(r->id, false) || !identifier(r->version, true) || !relative_file(r->manifest)) {
            ok = fail(error, capacity, "invalid artifact package requirement"); break;
        }
        bool found = false;
        for (size_t j = 0; j < project->count; j++) if (!strcmp(project->packages[j]->id, r->id)) {
            found = true;
            if (strcmp(project->packages[j]->version, r->version)) ok = fail(error, capacity,
                "package '%s' version mismatch: artifact requires %s, project provides %s", r->id, r->version, project->packages[j]->version);
        }
        if (!found) {
            char *manifest = join(directory, r->manifest);
            ok = manifest ? add_package_data(project, manifest, r->metadata, error, capacity) : fail(error, capacity, "cannot allocate manifest path");
            if (ok) {
                Package *added = project->packages[project->count - 1];
                if (strcmp(added->id, r->id) || strcmp(added->version, r->version))
                    ok = fail(error, capacity, "artifact requires %s@%s; manifest '%s' identifies %s@%s", r->id, r->version, manifest, added->id, added->version);
            }
            free(manifest);
        }
    }
    free(directory);
    if (ok && !override) ok = catalog(project, error, capacity);
    /* Explicit overrides may still add artifact-local packages. Rebuild its merged catalog. */
    if (ok && override) ok = catalog(project, error, capacity);
    if (!ok) { native_project_free(project); return NULL; }
    return project;
}
bool native_project_load(NativeProject *project, const NativeImports *imports, char *error, size_t capacity) {
    for (size_t i = 0; i < project->count; i++) {
        Package *package = project->packages[i];
        if (!package_used(package, imports) || package->instance) continue;
        char *path = join(package->directory, package->adapter);
        if (package->foreign) {
            bool ok = path ? native_foreign_load(package->foreign, path, error, capacity) : fail(error, capacity, "cannot allocate C library path");
            free(path); if (!ok) return false; continue;
        }
        const ObyNativePackageV1 *descriptor = NULL;
        package->library = path ? native_library_open(path, package->version, &descriptor, error, capacity) : NULL;
        if (!package->library) { if (!path) fail(error, capacity, "cannot allocate adapter path"); free(path); return false; }
        if (descriptor->version != OBY_NATIVE_SDK_VERSION || descriptor->size < sizeof *descriptor) {
            free(path); return fail(error, capacity, "unsupported SDK in adapter for '%s'", package->id);
        }
        if (!descriptor->id || strcmp(descriptor->id, package->id)) {
            free(path); return fail(error, capacity, "adapter ID does not match package '%s'", package->id);
        }
        /* Validate the complete live descriptor via the SDK, then compare its declarations. */
        package->instance = native_package_create(descriptor, native_package_services(), error, capacity);
        if (!package->instance) { free(path); return false; }
        NativeCatalog live = native_package_catalog(package->instance);
        if (live.count != package->export_count) { free(path); return fail(error, capacity, "package '%s' export count does not match manifest", package->id); }
        const NativeHost *host = native_package_host(package->instance);
        for (size_t j = 0; j < package->export_count; j++)
            if (!host->resolve(host->context, &package->exports[j]).invoke) {
                free(path); return fail(error, capacity, "package '%s' export '%s' ABI/signature/flags do not match manifest", package->id, package->exports[j].name);
            }
        free(path);
    }
    for (size_t i = 0; imports && i < imports->count; i++)
        if (!project->host.resolve(project, &imports->items[i]).invoke)
            return fail(error, capacity, "missing or incompatible native import '%s'", imports->items[i].name);
    return true;
}
/* Runtime package files are immutable under one ID/version. Existing identical
   files are reused; different files are never silently overwritten. */
static bool write_runtime(const char *root, const char *relative, const unsigned char *data,
                          size_t size, char *error, size_t capacity) {
    if (!relative_file(relative)) return fail(error, capacity, "invalid deployed package path");
    char *path = join(root, relative);
    if (!path) return fail(error, capacity, "out of memory creating package path");
    for (char *p = path + strlen(root) + 1; *p; p++) if (*p == '/') {
        *p = 0; struct stat info;
        if (mkdir(path, 0755) && errno != EEXIST) { fail(error, capacity, "cannot create native package directory '%s'", path); free(path); return false; }
        if (lstat(path, &info) || !S_ISDIR(info.st_mode)) { fail(error, capacity, "unsafe native package directory '%s'", path); free(path); return false; }
        *p = '/';
    }
    struct stat info;
    if (!lstat(path, &info)) {
        size_t existing_size = 0;
        unsigned char *existing = S_ISREG(info.st_mode) ? read_file_sized(path, &existing_size) : NULL;
        bool same = existing && existing_size == size && !memcmp(existing, data, size);
        free(existing);
        if (!same) fail(error, capacity, "refusing to overwrite different runtime package file '%s'", path);
        free(path); return same;
    }
    FILE *file = fopen(path, "wbx");
    bool ok = file && fwrite(data, 1, size, file) == size;
    if (file && fclose(file)) ok = false;
    if (!ok) { fail(error, capacity, "cannot deploy native package file '%s'", path); if (file) remove(path); }
    free(path); return ok;
}
bool native_project_deploy(const NativeProject *project, const NativeImports *imports,
    const char *output, char *error, size_t capacity) {
    char *path = absolute(output), *root = path ? parent(path) : NULL; free(path);
    if (!root) return fail(error, capacity, "cannot resolve output directory");
    bool ok = true;
    for (size_t i = 0; ok && i < project->count; i++) {
        Package *package = project->packages[i];
        if (!package_used(package, imports)) continue;
        char *manifest = portable_manifest(package), *destination = manifest ? parent(manifest) : NULL;
        if (!manifest || !destination) ok = fail(error, capacity, "out of memory deploying package");
        for (size_t j = 0; ok && j <= package->file_count; j++) {
            const char *name = j ? package->files[j - 1] : package->adapter;
            char *source = join(package->directory, name), *relative = join(destination, name);
            size_t size = 0; unsigned char *data = source ? read_file_sized(source, &size) : NULL;
            ok = data && relative && write_runtime(root, relative, data, size, error, capacity);
            if (!relative) fail(error, capacity, "cannot allocate deployment path");
            if (!data) fail(error, capacity, "cannot read runtime file '%s' for package '%s'", source ? source : "?", package->id);
            free(data); free(source); free(relative);
        }
        if (ok && !package->embedded) ok = write_runtime(root, manifest, package->text, package->text_size, error, capacity);
        free(manifest); free(destination);
    }
    free(root); return ok;
}
void native_project_free(NativeProject *project) {
    if (!project) return;
    for (size_t i = project->count; i > 0; i--) package_free(project->packages[i - 1]);
    free(project->packages); free((void *)project->catalog.items); free(project->path); free(project);
}

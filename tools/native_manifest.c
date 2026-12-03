#include <stdio.h>
#include <stdlib.h>
#include "sdk/native_package.h"
#include "native/library.h"
extern const ObyNativePackageV1 *oby_native_package_v1(void);
extern const char *oby_native_package_version_v1(void);
static void string(const char *value) {
    putchar('"');
    for (const unsigned char *p = (const unsigned char *)value; *p; p++) {
        if (*p == '"' || *p == '\\') { putchar('\\'); putchar(*p); }
        else if (*p < 32) printf("\\u%04x", *p);
        else putchar(*p);
    }
    putchar('"');
}
int main(int argc, char **argv) {
    if (argc < 3) { fprintf(stderr, "usage: native_manifest <bindings.oby> <adapter-relative-path> [runtime-file...]\n"); return 1; }
    const ObyNativePackageV1 *package = oby_native_package_v1();
    const char *version = oby_native_package_version_v1();
    if (!package || package->version != OBY_NATIVE_SDK_VERSION || package->size < sizeof *package ||
        !package->id || !version || !package->exports || !package->export_count) return 1;
    for (size_t i = 0; i < package->export_count; i++)
        if (!native_abi_hash(package->exports[i].abi) || !package->exports[i].name || !package->exports[i].signature) return 1;
    printf("{\n  \"schema\":1,\n  \"sdk\":1,\n  \"id\":"); string(package->id);
    printf(",\n  \"version\":"); string(version);
    printf(",\n  \"target\":"); string(native_library_target());
    printf(",\n  \"source\":"); string(argv[1]);
    printf(",\n  \"adapter\":"); string(argv[2]);
    printf(",\n  \"files\":[");
    for (int i = 3; i < argc; i++) { if (i > 3) putchar(','); string(argv[i]); }
    printf("],\n  \"exports\":[\n");
    for (size_t i = 0; i < package->export_count; i++) {
        const ObyNativeExportV1 *item = &package->exports[i];
        if (i) printf(",\n");
        printf("    {\"name\":"); string(item->name); printf(",\"signature\":"); string(item->signature);
        printf(",\"abi_hash\":\"%016llx\",\"borrows_arguments\":%s,\"returns_owned\":%s}",
            (unsigned long long)native_abi_hash(item->abi),
            item->flags & OBY_NATIVE_BORROWS_ARGUMENTS ? "true" : "false",
            item->flags & OBY_NATIVE_RETURNS_OWNED ? "true" : "false");
    }
    printf("\n  ]\n}\n");
    return ferror(stdout) ? 1 : 0;
}

#include <stdio.h>
#include "native/image.h"
#include "native/project.h"
#include "bytecode/image.h"
#include "vm/vm.h"
#include "core/alloc_stats.h"
int native_run_image(const unsigned char *bytes, size_t length,
                     const char *artifact, const char *override) {
    Image image;
    if (!image_load(bytes, length, &image)) return -1;
    char error[2048];
    NativeProject *project = native_project_for_image(image.imports, artifact, override, error, sizeof error);
    int status = 1;
    if (!project || !native_project_load(project, image.imports, error, sizeof error))
        fprintf(stderr, "error: %s\n", error);
    else {
        VM vm;
        vm_init(&vm, image.global_size, native_project_host(project));
        alloc_stats_reset();
        status = vm_run(&vm, image.entry);
        alloc_stats_dump();
        vm_free(&vm);
    }
    image_free(&image);
    native_project_free(project);
    return status;
}

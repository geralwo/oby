#include "bytecode/image.h"
#include "vm/vm.h"
#include "core/alloc_stats.h"
int image_run(const unsigned char *data, size_t len, const NativeHost *host) {
    Image image;
    if (!image_load(data, len, &image)) return -1;
    VM vm;
    vm_init(&vm, image.global_size, host);
    alloc_stats_reset();
    int status = vm_run(&vm, image.entry);
    alloc_stats_dump();
    vm_free(&vm);
    image_free(&image);
    return status;
}

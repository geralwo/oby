#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "core/version.h"
#include "core/bundle.h"
#include "core/os.h"
#include "native/native.h"
#include "native/image.h"
#include "native/input.h"
#include "vm/vm.h"
#include "util.h"

int main(int argc, char **argv) {
    os_args_init(argc, argv);
    char self[4096];
    unsigned char *data = NULL;
    size_t length = 0;
    bool bundled = false;
    if (os_get_executable_path(argv[0], self, sizeof self)) {
        FILE *file = fopen(self, "rb");
        if (file) {
            BundleFooter footer;
            if (bundle_read_footer(file, &footer)) {
                bundled = true;
                if (footer.payload_type != OBY_BUNDLE_TYPE_IMAGE) {
                    fprintf(stderr, "error: unknown bundle payload type %u\n", footer.payload_type);
                    fclose(file); return 1;
                }
                data = bundle_read_payload(file, &footer);
                length = (size_t)footer.payload_len;
            }
            fclose(file);
        }
    }
    if (!bundled) {
        if (argc == 2 && (!strcmp(argv[1], "--help") || !strcmp(argv[1], "-h"))) {
            printf("usage: %s <program.obc> [arguments...]\n", argv[0]); return 0;
        }
        if (argc == 2 && (!strcmp(argv[1], "--version") || !strcmp(argv[1], "-v"))) {
            printf("oby-run %s\n", oby_version_str); return 0;
        }
        if (argc < 2) { fprintf(stderr, "usage: %s <program.obc> [arguments...]\n", argv[0]); return 1; }
        data = read_file_sized(argv[1], &length);
    }
    if (!data) { fprintf(stderr, "error: cannot read bytecode artifact\n"); return 1; }
    int status = native_run_image(data, length, bundled ? self : argv[1], NULL);
    free(data);
    input_shutdown();
    if (status < 0) {
        fprintf(stderr, "error: invalid or incompatible bytecode artifact\n"); return 1;
    }
    return status;
}

#ifndef OBY_NATIVE_IMAGE_H
#define OBY_NATIVE_IMAGE_H
#include <stddef.h>
/* Runtime host orchestration; the VM's generic image_run stays independent. */
int native_run_image(const unsigned char *bytes, size_t length,
                     const char *artifact, const char *project);
#endif

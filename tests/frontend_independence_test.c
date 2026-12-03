#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include "compiler/frontend.h"
static const char *empty_prelude(void *context, const char *path) {
    (void)context; (void)path; return "";
}
int main(void) {
    const char *text = "add := extern independent_add(int a, int b) -> int\nanswer := add(20, 22)\n";
    char *copy = malloc(strlen(text) + 1);
    if (!copy) return 1;
    strcpy(copy, text);
    NativeDecl declaration = {"independent_add", "(int, int) -> int", false, false, 0};
    Frontend frontend;
    frontend_init(&frontend);
    frontend.natives = (NativeCatalog){&declaration, 1};
    frontend.read_source = empty_prelude;
    bool ok = frontend_run(&frontend, "independent.oby", copy);
    frontend_free(&frontend);
    if (!ok) return 1;
    puts("frontend checks native declarations without a VM or native implementations");
    return 0;
}

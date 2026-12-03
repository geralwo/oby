/* JSON is a prelude library; keep the native boundary free of JSON handles. */
#include <stdio.h>
#include <string.h>
#include "native/native.h"
int main(void) {
    native_register_std();
    const char *names[] = {"json_parse", "json_free", "json_kind", "json_len",
        "json_key_at", "json_at", "json_get", "json_as_string", "json_as_int",
        "json_as_float", "json_as_bool", "json_to_minified", "json_to_pretty", "json_error"};
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++)
        if (native_find(names[i]) >= 0) return 1;
    if (native_find("str_to_double") < 0) return 1;
    puts("JSON lives in Oby, without native document handles");
    return 0;
}

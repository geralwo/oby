#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "core/string.h"
#include "native/native.h"

int main(void) {
    native_register_std();
    int to_cstr = native_find("str_to_cstr"), from_cstr = native_find("str_from_cstr");
    assert(to_cstr >= 0 && from_cstr >= 0);
    String *text = string_new("hello"), *copy = NULL;
    const char *pointer = NULL;
    assert(text);
    native_call(to_cstr, &text, &pointer);
    assert(!native_last_error() && pointer == string_data(text));
    assert(pointer[text->length] == 0);
    native_call(from_cstr, &pointer, &copy);
    assert(!native_last_error() && copy && copy != text && string_equal(copy, text));
    string_free(copy); string_free(text);

    text = string_new("");
    native_call(to_cstr, &text, &pointer);
    assert(!native_last_error() && pointer == string_data(text) && *pointer == 0);
    string_free(text);
    text = string_new_len("a\0b", 3);
    native_call(to_cstr, &text, &pointer);
    assert(native_last_error() && !pointer);
    string_free(text);
    text = NULL;
    native_call(to_cstr, &text, &pointer);
    assert(native_last_error() && !pointer);
    native_call(from_cstr, &pointer, &copy);
    assert(native_last_error() && !copy);
    puts("C strings: borrowed storage, independent copies, terminators and invalid inputs");
    return 0;
}

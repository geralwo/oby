/* The json natives, called directly through the registry. The natives take the
   C-layout argument block, so the test builds the same structs the compiler
   would. Built and run by `./compile.sh test`. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "core/string.h"
#include "native/native.h"

static int fails = 0;

static void check(const char *what, long long got, long long want) {
    printf("%s: %s\n", what, got == want ? "ok" : "FAIL");
    if (got != want) fails++;
}

static String *str_value(const char *text) {
    return string_new_len(text, strlen(text));
}

/* The argument blocks, matching the registered signatures. */
typedef struct { String *text; } parse_args;
typedef struct { int64_t handle; } handle_args;
typedef struct { int64_t handle; int32_t index; } index_args;
typedef struct { int64_t handle; String *key; } get_args;
typedef struct { int64_t handle; String *indent, *newline; } pretty_args;

static int64_t parse_doc(int id, String *text) {
    parse_args a = { text };
    int64_t r = 0;
    native_call(id, &a, &r);
    return r;
}

static int32_t handle_int(int id, int64_t handle) {
    handle_args a = { handle };
    int32_t r = 0;
    native_call(id, &a, &r);
    return r;
}

static int64_t handle_i64(int id, int64_t handle) {
    handle_args a = { handle };
    int64_t r = 0;
    native_call(id, &a, &r);
    return r;
}

static double handle_f64(int id, int64_t handle) {
    handle_args a = { handle };
    double r = 0;
    native_call(id, &a, &r);
    return r;
}

static String *handle_str(int id, int64_t handle) {
    handle_args a = { handle };
    String *r = NULL;
    native_call(id, &a, &r);
    return r;
}

static void handle_void(int id, int64_t handle) {
    handle_args a = { handle };
    native_call(id, &a, NULL);
}

static String *index_str(int id, int64_t handle, int32_t index) {
    index_args a = { handle, index };
    String *r = NULL;
    native_call(id, &a, &r);
    return r;
}

static int64_t index_i64(int id, int64_t handle, int32_t index) {
    index_args a = { handle, index };
    int64_t r = 0;
    native_call(id, &a, &r);
    return r;
}

static int64_t get_i64(int id, int64_t handle, String *key) {
    get_args a = { handle, key };
    int64_t r = 0;
    native_call(id, &a, &r);
    return r;
}

static String *pretty_str(int id, int64_t handle) {
    pretty_args a = { handle, NULL, NULL };
    String *r = NULL;
    native_call(id, &a, &r);
    return r;
}

static String *error_str(int id) {
    String *r = NULL;
    native_call(id, NULL, &r);
    return r;
}

/* The C string of a String (the test's own strings are NUL-terminated). */
static const char *text_of(const String *s) {
    return s ? string_data(s) : "";
}

int main(void) {
    native_init();
    native_register_std();

    int parse = native_find("json_parse");
    int free_ = native_find("json_free");
    int kind = native_find("json_kind");
    int len = native_find("json_len");
    int key_at = native_find("json_key_at");
    int at = native_find("json_at");
    int get = native_find("json_get");
    int as_string = native_find("json_as_string");
    int as_int = native_find("json_as_int");
    int as_float = native_find("json_as_float");
    int as_bool = native_find("json_as_bool");
    int minified = native_find("json_to_minified");
    int pretty = native_find("json_to_pretty");
    int error = native_find("json_error");
    check("the json natives are registered",
          parse >= 0 && free_ >= 0 && kind >= 0 && len >= 0 && key_at >= 0 &&
              at >= 0 && get >= 0 && as_string >= 0 && as_int >= 0 &&
              as_float >= 0 && as_bool >= 0 && minified >= 0 && pretty >= 0 &&
              error >= 0,
          1);

    /* Every kind, an embedded NUL, a fractional and an out-of-range number. */
    int64_t doc = parse_doc(parse, str_value(
        "{\"s\":\"a\\u0000b\",\"n\":1.9,\"big\":1e30,\"t\":true,\"nil\":null,"
        "\"xs\":[10,20]}"));
    check("parse yields a document", doc != 0, 1);
    check("kind is object", handle_int(kind, doc), 1);
    check("len counts members", handle_int(len, doc), 6);
    check("key_at finds a member name",
          strcmp(text_of(index_str(key_at, doc, 1)), "n") == 0, 1);

    int64_t s = get_i64(get, doc, str_value("s"));
    String *s_text = handle_str(as_string, s);
    check("a string keeps its length", (long long)s_text->length, 3);
    check("... and its embedded NUL",
          memcmp(string_data(s_text), "a\0b", 3) == 0, 1);
    check("the writer escapes the NUL",
          strcmp(text_of(handle_str(minified, s)), "\"a\\u0000b\"") == 0, 1);

    check("as_int truncates", handle_i64(as_int, get_i64(get, doc, str_value("n"))), 1);
    check("an out-of-range number reads 0",
          handle_i64(as_int, get_i64(get, doc, str_value("big"))), 0);
    double f = handle_f64(as_float, get_i64(get, doc, str_value("n")));
    check("as_float reads the number", f > 1.89 && f < 1.91, 1);
    check("as_string of a number is its text",
          strcmp(text_of(handle_str(as_string,
                                    get_i64(get, doc, str_value("big")))),
                 "1e30") == 0,
          1);

    check("as_bool of true", handle_int(as_bool, get_i64(get, doc, str_value("t"))), 1);
    check("as_bool of a string", handle_int(as_bool, get_i64(get, doc, str_value("s"))), 0);

    int64_t nil = get_i64(get, doc, str_value("nil"));
    check("null is a real value", nil != 0, 1);
    check("... of kind null", handle_int(kind, nil), 6);
    int64_t missing = get_i64(get, doc, str_value("nope"));
    check("a missing member is handle 0", missing, 0);
    check("... of kind none", handle_int(kind, missing), 0);

    int64_t xs = get_i64(get, doc, str_value("xs"));
    check("an array's element count", handle_int(len, xs), 2);
    check("at reads an element", handle_i64(as_int, index_i64(at, xs, 1)), 20);
    check("at out of range is handle 0", index_i64(at, xs, 9), 0);
    String *xs_min = handle_str(minified, xs);
    check("a value minifies", strcmp(text_of(xs_min), "[10,20]") == 0, 1);
    check("... with an exact length", (long long)xs_min->length, 7);
    String *xs_pretty = pretty_str(pretty, xs);
    check("pretty output is multi-line",
          strchr(text_of(xs_pretty), '\n') != NULL, 1);
    check("... and carries no terminator",
          (long long)(xs_pretty->length == strlen(text_of(xs_pretty))), 1);

    /* A failed parse: handle 0, and the error names the place. */
    int64_t bad = parse_doc(parse, str_value("{\"a\": [1, 2,]}"));
    check("a trailing comma is refused", bad, 0);
    String *message = error_str(error);
    check("the error names the byte",
          strstr(text_of(message), "byte ") != NULL, 1);
    printf("       parse error: %s\n", text_of(message));

    handle_void(free_, doc);
    handle_void(free_, 0);
    printf("  ok   freeing a document and a handle-0 Json\n");

    /* A fresh successful parse clears the error. */
    int64_t again = parse_doc(parse, str_value("7"));
    check("a scalar document parses", handle_i64(as_int, again), 7);
    String *cleared = error_str(error);
    check("a success clears the error", text_of(cleared)[0] == '\0', 1);
    handle_void(free_, again);

    if (fails) {
        printf("%d failure(s)\n", fails);
        return 1;
    }
    printf("json natives ok\n");
    return 0;
}

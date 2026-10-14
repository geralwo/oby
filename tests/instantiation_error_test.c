#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "compiler/frontend.h"

/* An error inside an instantiated generic body is reported at the
   instantiation site, with the body kept as a context note — the prelude is
   context, not the location. */

static int failures = 0;

static void check(int cond, const char *what) {
    if (!cond) {
        printf("FAIL: %s\n", what);
        failures++;
    }
}

int main(void) {
    const char *text = "xs = List<object>()\n";
    char *source = (char *)malloc(strlen(text) + 1);
    if (!source) return 1;
    memcpy(source, text, strlen(text) + 1);

    Frontend fe;
    frontend_init(&fe);
    diag_set_capture(&fe.diag, true);

    bool ok = frontend_run(&fe, "test.oby", source);   /* takes `source` */
    check(!ok, "the instantiation is an error");

    DiagEntry *entry = NULL;
    for (size_t i = 0; i < array_length(fe.diag.entries); i++) {
        DiagEntry *e = (DiagEntry *)array_get(fe.diag.entries, i);
        if (e && e->severity == 1) { entry = e; break; }
    }
    check(entry != NULL, "an error was captured");
    check(entry && entry->file && strcmp(entry->file, "test.oby") == 0,
          "reported in the script, not the prelude");
    check(entry && entry->line == 1, "reported at the instantiation line");
    check(entry && strstr(entry->message, "cannot order") != NULL,
          "keeps the body's message");
    check(entry && strstr(entry->message, "src/prelude/List.oby") != NULL,
          "keeps the body as context");

    frontend_free(&fe);
    if (failures) {
        printf("%d failure(s)\n", failures);
        return 1;
    }
    printf("instantiation diagnostics ok\n");
    return 0;
}

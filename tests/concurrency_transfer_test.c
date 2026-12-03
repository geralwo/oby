#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "compiler/frontend.h"
#include "compiler/concurrency.h"
#include "native/native.h"

int main(void) {
    Frontend frontend;
    frontend_init(&frontend); frontend.natives = native_catalog();
    assert(frontend_run(&frontend, "transfer.oby", strdup(
        "Inline := struct { int number; double weight }\n"
        "Pointers := struct { ref<int> pointer; ref<void> opaque }\n"
        "ManyRefs := struct Pointers[2]\n"
        "Flags := enum { A, B }\n"
        "Owner := type { text := \"\"; values := [0] }\n"
        "Borrower := type { ref<int> pointer = null }\n"
        "Recursive := type { Recursive[] children = [] }\n"
        "Behavior := type { run := () -> int { return 42 } }\n"
        "Erased := type { object payload = null }\n"
        "type Operation = (int) -> int\n")));
    static const struct { const char *name; uint32_t requirements; } cases[] = {
        {"int", CONCURRENCY_TRANSFER_INLINE}, {"Inline", CONCURRENCY_TRANSFER_INLINE},
        {"Pointers", CONCURRENCY_TRANSFER_BORROWED}, {"String", CONCURRENCY_TRANSFER_OWNED},
        {"ManyRefs", CONCURRENCY_TRANSFER_BORROWED}, {"Flags", CONCURRENCY_TRANSFER_INLINE},
        {"Owner", CONCURRENCY_TRANSFER_OWNED}, {"Borrower", CONCURRENCY_TRANSFER_OWNED | CONCURRENCY_TRANSFER_BORROWED},
        {"Recursive", CONCURRENCY_TRANSFER_OWNED}, {"Operation", CONCURRENCY_TRANSFER_CALLABLE},
        {"Behavior", CONCURRENCY_TRANSFER_OWNED | CONCURRENCY_TRANSFER_CALLABLE},
        {"Erased", CONCURRENCY_TRANSFER_OWNED | CONCURRENCY_TRANSFER_UNKNOWN},
        {"object", CONCURRENCY_TRANSFER_OWNED | CONCURRENCY_TRANSFER_UNKNOWN}
    };
    for (size_t i = 0; i < sizeof cases / sizeof *cases; i++) {
        Symbol *symbol = scope_lookup(frontend.sema.global, cases[i].name);
        assert(symbol);
        uint32_t actual = concurrency_transfer_requirements(symbol->type);
        if (actual != cases[i].requirements) {
            fprintf(stderr, "%s transfer %u expected %u\n", cases[i].name, actual, cases[i].requirements);
            abort();
        }
    }
    assert(concurrency_transfer_requirements(NULL) == CONCURRENCY_TRANSFER_UNKNOWN);
    frontend_free(&frontend);
    puts("transfer type shapes distinguish inline, owning, callable, borrowed and unknown data without assuming alias exclusivity");
    return 0;
}

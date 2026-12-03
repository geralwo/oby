#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "compiler/frontend.h"
#include "backend/bytecode.h"
#include "native/native.h"
#include "vm/vm.h"

static char *copy_source(const char *text) {
    char *source = malloc(strlen(text) + 1);
    if (source) strcpy(source, text);
    return source;
}

int main(void) {
    const char *text =
        "Node := type { label := \"\"; Node child = null }\n"
        "sum := (int n) -> int { total := 0; for (i := 0; i < n; i += 1) { total += i }; return total }\n"
        "accept := (move Node node) { panic(\"intentional native failure\") }\n"
        "work := () { Node root = { label = \"root ${1}\"; child = { label = \"child ${2}\" } }; accept(root) }\n"
        "work()\n";
    native_init();
    Frontend frontend;
    frontend_init(&frontend);
    frontend.natives = native_catalog();
    char *source = copy_source(text);
    if (!source || !frontend_run(&frontend, "static_cleanup.oby", source)) return 1;
    BytecodeProgram *program = bytecode_generate(&frontend.sema, &frontend.arena);
    if (!program || sizeof(Obj) != 8 || sizeof(Object) != 8) return 1;
    bool found = false;
    for (size_t i = 0; i < program->functions->length; i++) {
        Function *function = *(Function **)array_get(program->functions, i);
        if (!function->name || strcmp(function->name, "sum")) continue;
        found = true;
        if (function->cleanup_count) return 1;
        for (size_t j = 0; j < function->code_len; j++) {
            OpCode op = OP_GET(function->code[j]);
            if (op == OP_SCOPE_ENTER || op == OP_SCOPE_LEAVE || op == OP_KEEP_SCOPE ||
                op == OP_ADOPT || op == OP_DROP_TYPED || op == OP_DROP_IF) return 1;
        }
    }
    if (!found) return 1;
    VM vm;
    vm_init(&vm, program->global_size, native_host());
    if (vm_run(&vm, program->main) == 0 || vm.frame_count) return 1;
    vm_free(&vm);
    bytecode_program_free(program);
    frontend_free(&frontend);
    puts("scalar loops have no ownership instructions; native errors unwind owners");
    return 0;
}

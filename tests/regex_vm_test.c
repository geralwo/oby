#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "compiler/frontend.h"
#include "backend/bytecode.h"
#include "bytecode/image.h"
#include "native/native.h"
#include "vm/vm.h"

int main(void) {
    const char *text =
        "if Regex::last_error() != \"\" { panic(\"shared regex error state\") }\n"
        "r := /(a?)*(b+)/\n"
        "m := r.find(\"aaabb\")\n"
        "if m == null { panic(\"missing regex match\") }\n"
        "if m.group(1) != \"\" or m.group(2) != \"bb\" { panic(\"bad captures\") }\n"
        "if Regex::compile(\"(\") != null { panic(\"invalid pattern accepted\") }\n";
    char *source = malloc(strlen(text) + 1);
    if (!source) return 1;
    strcpy(source, text);
    native_init();
    Frontend frontend;
    frontend_init(&frontend);
    frontend.natives = native_catalog();
    if (!frontend_run(&frontend, "regex_vm.oby", source)) return 1;
    BytecodeProgram *program = bytecode_generate(&frontend.sema, &frontend.arena);
    frontend_free(&frontend);
    if (!program) return 1;

    VM first, second;
    vm_init(&first, program->global_size, native_host());
    vm_init(&second, program->global_size, native_host());
    if (vm_run(&first, program->main) || vm_run(&second, program->main)) return 1;
    vm_free(&second);
    vm_free(&first);

    size_t length;
    unsigned char *bytes = image_write((Function **)array_data(program->functions),
        array_length(program->functions), 0, program->global_size, &length);
    bytecode_program_free(program);
    if (!bytes) return 1;
    int status = image_run(bytes, length, native_host());
    free(bytes);
    if (status) return 1;
    puts("regex programs outlive the compiler, run in independent VMs and round-trip through images");
    return 0;
}

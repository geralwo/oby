#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include "compiler/frontend.h"
#include "backend/bytecode.h"
#include "native/native.h"
#include "vm/vm.h"

static Object *saved;
static void retain(void *args, void *result) {
    (void)result;
    memcpy(&saved, args, sizeof saved);
}

int main(void) {
    const char *text =
        "capture := extern manual_test_capture(object value) -> void\n"
        "Child := type { text := \"\" }\n"
        "Root := type { text := \"\"; Child child = null }\n"
        "run := () {\n"
        "    root := malloc<Root>()\n"
        "    root.text = \"root ${1}\"\n"
        "    root.child = { text = \"child ${2}\" }\n"
        "    capture(root)\n"
        "}\nrun()\n";
    native_init();
    if (!native_add("manual_test_capture", retain, "(object) -> void")) return 1;
    for (int iteration = 0; iteration < 100; iteration++) {
        char *source = malloc(strlen(text) + 1);
        if (!source) return 1;
        strcpy(source, text);
        Frontend frontend;
        frontend_init(&frontend);
    frontend.natives = native_catalog();
        if (!frontend_run(&frontend, "manual_tree.oby", source)) return 1;
        BytecodeProgram *program = bytecode_generate(&frontend.sema, &frontend.arena);
        VM vm;
        vm_init(&vm, program->global_size, native_host());
        if (vm_run(&vm, program->main)) return 1;
        DropSchema *schema = drop_schema_retain(program->schema);
        uint32_t root_type = drop_schema_find(program->schema, "Root");
        if (root_type == DROP_NONE) return 1;
        vm_free(&vm);
        bytecode_program_free(program);
        frontend_free(&frontend);
        if (!saved || sizeof(Obj) != 8) return 1;
        String *label;
        Object *child;
        memcpy(&label, object_data(saved), sizeof label);
        memcpy(&child, object_data(saved) + sizeof(void *), sizeof child);
        String *child_label;
        memcpy(&child_label, object_data(child), sizeof child_label);
        if (strcmp(string_data(label), "root 1") ||
            strcmp(string_data(child_label), "child 2")) return 1;
        ob_destroy(schema, root_type, (Obj *)saved);
        drop_schema_release(schema);
        saved = NULL;
    }
    puts("manual trees survive VM teardown");
    return 0;
}

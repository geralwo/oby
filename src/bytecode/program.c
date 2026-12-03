#include <stdlib.h>
#include "bytecode/program.h"

void bytecode_program_free(BytecodeProgram *p) {
    if (!p) return;
    for (size_t i = 0; i < array_length(p->functions); i++) {
        Function *fn = *(Function **)array_get(p->functions, i);
        function_free(fn);
        ob_free((Obj *)fn);
    }
    array_destroy(p->functions);
    drop_schema_release(p->schema);
    native_imports_free(p->imports);
    free(p);
}

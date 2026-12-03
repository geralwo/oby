#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "compiler/frontend.h"
#include "compiler/concurrency.h"
#include "native/native.h"

typedef struct { ConcurrencyTransfer values[8]; size_t count; } Boundaries;
static void find(ASTNode *node, void *context) {
    if (!node || node->kind == AST_FUNC_LITERAL) return;
    Boundaries *boundaries = context;
    if (node->kind == AST_CALL && node->as.call.callee->sym &&
        !strcmp(node->as.call.callee->sym->name, "accept")) {
        assert(boundaries->count < 8 && node->as.call.args->length == 1);
        boundaries->values[boundaries->count++] = (ConcurrencyTransfer){
            *(ASTNode **)array_get(node->as.call.args, 0), node->as.call.callee->type->params[0]};
    }
    ast_for_each_child(node, context, find);
}
static void check(const char *declarations, const char *parameters, const char *body, const char *failure) {
    char source[8192];
    int size = snprintf(source, sizeof source, "%s\nrun := (%s) {\n%s\n}\n", declarations, parameters, body);
    assert(size > 0 && (size_t)size < sizeof source);
    Frontend frontend;
    frontend_init(&frontend); frontend.natives = native_catalog();
    diag_set_capture(&frontend.diag, true);
    if (!frontend_run(&frontend, "handoff.oby", strdup(source))) {
        fprintf(stderr, "invalid handoff fixture:\n%s", source);
        for (size_t i = 0; i < array_length(frontend.diag.entries); i++)
            fprintf(stderr, "%s\n", ((DiagEntry *)array_get(frontend.diag.entries, i))->message);
        abort();
    }
    Symbol *symbol = scope_lookup(frontend.sema.global, "run");
    assert(symbol && symbol->decl->kind == AST_ASSIGN);
    ASTNode *region = symbol->decl->as.assign.value;
    Boundaries boundaries = {0};
    find(region->as.func.body, &boundaries);
    assert(boundaries.count);
    bool result = concurrency_require_transfers(&frontend.sema, region, boundaries.values, boundaries.count);
    if (result != (failure == NULL)) {
        fprintf(stderr, "handoff %d expected %s in:\n%s", result, failure ? failure : "success", source);
        for (size_t i = 0; i < array_length(frontend.diag.entries); i++)
            fprintf(stderr, "%s\n", ((DiagEntry *)array_get(frontend.diag.entries, i))->message);
        abort();
    }
    if (failure) {
        assert(frontend.diag.entries && frontend.diag.entries->length);
        DiagEntry *entry = array_get(frontend.diag.entries, frontend.diag.entries->length - 1);
        if (!strstr(entry->message, failure)) {
            fprintf(stderr, "expected %s, got %s\n%s", failure, entry->message, source);
            abort();
        }
        assert(!strcmp(entry->file, "handoff.oby"));
    }
    frontend_free(&frontend);
}
int main(void) {
    const char *array = "accept := (move int[] values) {}";
    check(array, "", "values := [1, 2]\naccept(move values)", NULL);
    check(array, "", "accept([1, 2])", NULL);
    check(array, "", "first := [1]\nsecond := [2]\naccept(move first)\naccept(move second)", NULL);
    check("accept := (int[] values) {}", "", "values := [1]\naccept(values)\naccept(values)", "parent uses");
    check(array, "", "values := [1, 2]\nalias := values\naccept(move values)", "live scoped alias");
    check(array, "", "values := [1, 2]\nref<int> item = values[0]\naccept(move values)", "live scoped alias");
    check(array, "", "values := [1, 2]\nref<int> item = values[0]\nitem = 42\naccept(move values)", "live scoped alias");
    check(array, "", "values := [1, 2]\nif 1 { alias := values; assert(alias.length == 2) }\naccept(move values)", NULL);
    check(array, "", "values := [1, 2]\nif 1 { ref<int> item = values[0]; item = 42 }\naccept(move values)", NULL);
    check(array, "", "values := [1, 2]\nfirst := move values\naccept(move first)", NULL);
    check(array, "", "values := [1, 2]\naccept(move values)\nprint(\"${values.length}\")", "parent uses");
    check(array, "", "values := [1, 2]\nfirst := move values\naccept(move first)\nprint(\"${values.length}\")", "parent uses");
    check(array, "", "values := [1, 2]\naccept(move values)\nvalues = [3]\nassert(values[0] == 3)", NULL);
    check(array, "", "values := [1, 2]\nvalues.push(3)\naccept(move values)", NULL);
    check("accept := (int number) {}", "", "values := [1]\nref<int> item = values[0]\naccept(item)", NULL);
    check("accept := (ref<int[]> values) {}", "", "values := [1]\naccept(values)", "borrowed references");
    check(array, "move int[] values", "accept(move values)", "unproven construction");
    check(array, "int condition", "values := [1]\nif condition { alias := values }\naccept(move values)", "unproven construction");
    check(array, "int condition", "values := [1]\nif condition { accept(move values) }", "control-flow transfer");
    check(array, "", "for (i := 0; i < 1; i += 1) { values := [1]; accept(move values) }", NULL);
    check(array, "int condition", "if condition { values := [1]; accept(move values) }", NULL);
    check("accept := (int[] values) {}", "", "values := [1]\nfor (i := 0; i < 1; i += 1) { accept(values) }", "control-flow transfer");
    check("accept := (int[] values) {}", "", "for (values := [1]; values.length > 0; values = [2]) { accept(values) }", "control-flow transfer");
    check("accept := (int[] values) {}", "int condition", "values := [1]\nif condition { values = [2]; accept(values) }", "control-flow transfer");
    check(array, "", "for (i := 0; i < 1; i += 1) { values := [1]; alias := values; accept(move values) }", "live scoped alias");
    check("read := (int[] values) -> int { return values.length }\naccept := (move int[] values) {}", "",
        "values := [1]\nsize := read(values)\naccept(move values)", NULL);
    check(array, "", "values := [1]\nreader := () -> int { return values.length }\naccept(move values)", "unproven construction");
    check("make := () -> int[] { return [1] }\naccept := (move int[] values) {}", "",
        "values := make()\naccept(move values)", "unproven construction");
    check("type Row = int[]\naccept := (move Row[] rows) {}", "", "Row[] rows = [[1], [2]]\naccept(move rows)", NULL);
    check("type Row = int[]\naccept := (move Row[] rows) {}", "", "Row[] rows = [[1], [2]]\nrow := rows[0]\naccept(move rows)", "live scoped alias");
    check("Box := type { value := 0; text := \"\" }\naccept := (move Box value) {}", "int number",
        "Box box = { value = number; text = \"value ${number}\" }\naccept(move box)", NULL);
    check("Box := type { value := 0 }\naccept := (move Box value) {}", "",
        "Box box = {}\nref<int> field = box.value\naccept(move box)", "live scoped alias");
    check("Box := type { ref<int> field = null }\naccept := (move Box value) {}", "", "Box box = {}\naccept(move box)", "borrowed references");
    check("accept := (move String text) {}", "", "text := \"value ${1}\"\naccept(move text)", NULL);
    check("accept := (move String text) {}", "", "text := \"literal\"\naccept(text)\nprint(text)", NULL);
    check("accept := (byte[] bytes) {}", "",
        "bytes := \"literal\".buffer\nif 1 { text := \"dynamic ${1}\"; bytes = text.buffer }\naccept(bytes)",
        "not an exclusively owned local");
    check("int[] saved = []\naccept := (int[] values) {}", "",
        "values := [1]\n$saved = values\n$saved = null\naccept(values)", "not an exclusively owned local");
    check("accept := (String text) {}", "", "text := \"literal\"\ntext += \" suffix\"\naccept(text)\nprint(text)", "parent uses");
    check("accept := (String text) {}", "",
        "text := \"literal\"\nalias := text\ntext += \" suffix\"\naccept(alias)\nprint(alias)", NULL);
    check("read := (int[] values) -> String { return \"x\" }\nBox := type { values := [1]; text := read(values) + \"suffix\" }\naccept := (move Box box) {}", "",
        "Box box = {}\naccept(move box)", "unproven construction");
    check(array, "", "values := [1]\nitem := ref values[0]\naccept(move values)", "live scoped alias");
    check("keep := (ref<int> value) {}\naccept := (move int[] values) {}", "",
        "values := [1]\nkeep(values[0])\naccept(move values)", NULL);
    check("Holder := type { ref<int> item = null }\naccept := (move int[] values) {}", "",
        "values := [1]\nHolder holder = { item = values[0] }\naccept(move values)", "unproven construction");
    check("type Loan = ref<int>\naccept := (move int[] values) {}", "",
        "values := [1]\nLoan[] loans = [ref values[0]]\naccept(move values)", "unproven construction");
    check("read := (int value) -> int { return value }\naccept := (move int[] values) {}", "",
        "values := [1]\nif 1 { ref<int> item = values[0]; result := read(item) }\naccept(move values)", NULL);
    check(array, "int condition", "values := [1]\nview := condition ? values : values\naccept(move values)", "unproven construction");
    check("read := (int[] values) -> int { return 1 }\nBox := type { values := [1]; unused := [read(values); 0] }\naccept := (move Box box) {}", "",
        "Box box = {}\naccept(move box)", "unproven construction");
    check("edit := (int[] values) { values[0] = 4 }\naccept := (move int[] values) {}", "",
        "values := [1]\nedit(values)\naccept(move values)", NULL);
    check("grow := (int[] values) { values.push(4) }\naccept := (move int[] values) {}", "",
        "values := [1]\ngrow(values)\naccept(move values)", "unproven construction");
    check("first := (int[] values) -> ref<int> { return values[0] }\naccept := (move int[] values) {}", "",
        "values := [1]\nitem := first(values)\naccept(move values)", "unproven construction");
    check("type Row = int[]\ntype Loan = ref<Row>\naccept := (move int[] values) {}", "",
        "Loan[] loans = []\nvalues := [1]\nloans.push(values)\naccept(move values)", "unproven construction");
    const char *job = "type Job = () -> int\naccept := (move Job worker) {}";
    check("type Base = {}\ntype Derived extends Base = { values := [1] }\naccept := (Base value) {}", "",
        "Derived value = {}\naccept(value)", "concrete destruction type");
    check(job, "", "worker := () -> int { return 1 }\naccept(worker)", NULL);
    check(job, "", "number := 4\nworker := () -> int { return number }\naccept(move worker)", NULL);
    check(job, "", "values := [1]\nworker := () [move values] -> int { return values.length }\naccept(move worker)", NULL);
    check(job, "", "values := [1]\naccept(() [move values] -> int { return values.length })", NULL);
    check("length := (int[] values) -> int { return values.length }\ntype Job = () -> int\naccept := (move Job worker) {}", "",
        "values := [1]\nworker := () [move values] -> int { return length(values) }\naccept(move worker)", NULL);
    check("State := type { count := 0 }\ntype Job = () -> int\naccept := (move Job worker) {}", "",
        "State state = {}\nworker := () [move state] -> int { return state.count }\naccept(move worker)", NULL);
    check(job, "", "values := [1]\nhelper := () [move values] -> int { return values.length }\nworker := () -> int { return helper() }\naccept(move worker)", "unverified concurrency effects");
    check(job, "", "values := [1]\nalias := values\nworker := () [move values] -> int { return values.length }\naccept(move worker)", "live scoped alias");
    check(job, "", "values := [1]\nworker := () [move values] -> int { return values.length }\nif 1 { alias := values }\naccept(move worker)", NULL);
    check(job, "", "values := [1]\nworker := () -> int { return values.length }\naccept(move worker)", "unproven construction");
    check(job, "", "values := [1]\nworker := () [move values] -> int { return values.length }\naccept(move worker)\nassert(values.length == 1)", "parent uses");
    check(job, "", "values := [1]\nworker := () [move values] -> int { return values.length }\nalias := worker\naccept(move worker)", "live scoped alias");
    check(job, "", "text := \"literal\"\nworker := () -> int { return text.length }\naccept(move worker)", NULL);
    check(job, "", "text := \"value ${1}\"\nworker := () -> int { return text.length }\naccept(move worker)", "unproven construction");
    check("int state = 0\ntype Job = () -> int\naccept := (move Job worker) {}", "",
        "worker := () -> int { return $state }\naccept(worker)", "unverified concurrency effects");
    check(job, "", "worker := () -> int { print(\"worker\"); return 1 }\naccept(worker)", "unverified concurrency effects");
    check("type Job = () -> ref<int>\naccept := (move Job worker) {}", "",
        "values := [1]\nworker := () [move values] -> ref<int> { return values[0] }\naccept(move worker)", "unverified concurrency effects");
    puts("checked handoffs prove scoped helpers and moved closure graphs; unproven effects fail closed");
    return 0;
}

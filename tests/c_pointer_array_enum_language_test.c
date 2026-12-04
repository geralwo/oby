#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "compiler/frontend.h"
#include "interface/native_abi.h"
#include "native/native.h"
#include "native/foreign.h"
#include "json.h"
static void rejects(const char *source, const char *reason) {
    Frontend f; frontend_init(&f); f.natives=native_catalog(); diag_set_capture(&f.diag,true);
    bool ok=frontend_run(&f,"c-pointer-enum-invalid.oby",strdup(source)), found=false;
    for(size_t i=0;i<array_length(f.diag.entries);i++) if(strstr(((DiagEntry *)array_get(f.diag.entries,i))->message,reason)) found=true;
    if(ok || !found) {
        fprintf(stderr,"expected %s in %s\n",reason,source);
        for(size_t i=0;i<array_length(f.diag.entries);i++) fprintf(stderr,"%s\n",((DiagEntry *)array_get(f.diag.entries,i))->message);
        abort();
    }
    frontend_free(&f);
}
static void accepts(const char *source) {
    Frontend f; frontend_init(&f); f.natives=native_catalog();
    if(!frontend_run(&f,"c-pointer-enum-valid.oby",strdup(source))) abort();
    frontend_free(&f);
}
static void metadata(const char *underlying, bool accepted) {
    char types_text[256],error[256];snprintf(types_text,sizeof types_text,"{\"Mode\":{\"enum\":\"%s\"}}",underlying);
    const char *export_text="[{\"name\":\"probe\",\"signature\":\"test\",\"parameters\":[\"Mode\"],\"result\":\"Mode\"}]";
    struct json_value_s *types=json_parse(types_text,strlen(types_text)),*exports=json_parse(export_text,strlen(export_text));assert(types && exports);
    NativeForeign *foreign=native_foreign_read(types,exports,error,sizeof error);
    if((foreign!=NULL)!=accepted) { fprintf(stderr,"enum metadata %s (%s)\n",underlying,error);abort(); }
    native_foreign_free(foreign);free(types);free(exports);
}
int main(void) {
    accepts("Pointers := struct ref<void>[3]\nrun := () { Pointers p=[null,null,null]; p[1]=null; ref<ref<void>> first=ref p[0] }\nrun()");
    accepts("type Handle\nPointers := struct ref<Handle>[2]\nrun := () { Pointers p=[null,null]; assert(p[0]==null) }");
    accepts("Api := extern \"C\" \"libfixture.so\" { Mode := enum { Zero=uint(0), High=uint(4294967295), Alias=uint(4294967295) }; Record := struct { Mode kind; int value }; type Operation = cfunc<(Mode) -> Mode>; apply(Mode value,Operation operation) -> Mode }");
    rejects("Pointers := struct ref<void>[3]\nrun := (int index) { Pointers p=[null,null,null]; x := p[index] }","must be a constant");
    rejects("Pointers := struct ref<void>[3]\nrun := () { Pointers p=[null,null,null]; x := p[3] }","out of range");
    rejects("Bad := struct ref<String>[2]","inline value");
    rejects("Mode := enum { Flag=true }\nextern \"C\" \"libfixture.so\" { apply(Mode value) -> void }","C-compatible");
    rejects("Mode := enum { Flag=float(1) }\nextern \"C\" \"libfixture.so\" { apply(Mode value) -> void }","C-compatible");
    rejects("Mode := enum { Flag=\"value\" }\nextern \"C\" \"libfixture.so\" { apply(Mode value) -> void }","C-compatible");
    metadata("int",true);metadata("uint",true);metadata("uint64",true);
    metadata("bool",false);metadata("float",false);metadata("String",false);metadata("ref<void>",false);
    puts("C enum bases, pointer pack storage and existing constant-index checks pass");
    return 0;
}

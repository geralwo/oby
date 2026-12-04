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
    bool ok=frontend_run(&f,"incomplete-invalid.oby",strdup(source)), found=false;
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
    if(!frontend_run(&f,"incomplete-valid.oby",strdup(source))) abort();
    frontend_free(&f);
}
static void metadata(const char *result, const char *parameters, const char *extra_types, bool accepted) {
    char types_text[1024],exports_text[1024],error[256];
    snprintf(types_text,sizeof types_text,"{\"Handle\":{\"incomplete\":true}%s}",extra_types);
    snprintf(exports_text,sizeof exports_text,"[{\"name\":\"probe\",\"signature\":\"test\",\"parameters\":%s,\"result\":\"%s\"}]",parameters,result);
    struct json_value_s *types=json_parse(types_text,strlen(types_text)),*exports=json_parse(exports_text,strlen(exports_text));assert(types && exports);
    NativeForeign *foreign=native_foreign_read(types,exports,error,sizeof error);
    if((foreign!=NULL)!=accepted) { fprintf(stderr,"metadata: %s (%s)\n",exports_text,error);abort(); }
    native_foreign_free(foreign);free(types);free(exports);
}
int main(void) {
    accepts("type Handle\ntype Alias = ref<Handle>\nrun := () { Alias p=null; Alias q=p; assert(q==null) }\nrun()");
    accepts("type Alias = ref<Handle>\ntype Handle\nextern \"C\" \"libfixture.so\" { create() -> Alias; destroy(Alias handle) -> void }");
    accepts("Api := extern \"C\" \"libfixture.so\" { type Handle\n create() -> ref<Handle> }\nrun := () { ref<Api::Handle> p=null }");
    accepts("type Handle\ntype Operation = (ref<Handle>) -> ref<Handle>\nidentity := (ref<Handle> handle) -> ref<Handle> { return handle }\nrun := () { owner := Callback<Operation>(identity); assert(owner.pointer()(null)==null) }\nrun()");
    rejects("type Handle\nHandle value=null","no value layout");
    rejects("type Handle\nrun := () { value := Handle() }","constructor");
    rejects("type Handle\nrun := (Handle value) {}","no value layout");
    rejects("type Handle\nrun := () -> Handle { return null }","no value layout");
    rejects("type Handle\ntype Operation = (Handle) -> void","no value layout");
    rejects("type Handle\ntype Operation = () -> Handle","no value layout");
    rejects("type Handle\nHandle[] values=[]","no value layout");
    rejects("type Handle\nContainer := type { Handle value=null }","no value layout");
    rejects("type Handle\nContainer := struct { Handle value }","inline value type");
    rejects("type Handle\nContainer := struct Handle[2]","inline value");
    rejects("type Handle\nrun := (ref<Handle> p) { Handle value=p }","no value layout");
    rejects("type Handle\nrun := (ref<Handle> p) { p=42 }","no value layout");
    rejects("type Handle\nrun := (ref<Handle> p) { value := p.field }","member");
    rejects("type Handle\nrun := (ref<Handle> p) { value := p[0] }","index");
    rejects("type Handle\ntype Other\nrun := (ref<Handle> p) { ref<Other> q=p }","cannot bind");
    rejects("run := () { type Handle }","top level");
    rejects("type Handle\ntype Handle","redefine");
    rejects("type Handle\nHandle := struct int[1]","redefine");
    rejects("FirstApi := extern \"C\" \"libfixture.so\" { type Handle }\nSecondApi := extern \"C\" \"libfixture.so\" { type Handle }\nrun := (ref<FirstApi::Handle> first) { ref<SecondApi::Handle> second=first }","cannot bind");
    metadata("ref<Handle>","[\"ref<Handle>\"]","",true);
    metadata("Handle","[]","",false);
    metadata("void","[\"Handle\"]","",false);
    metadata("void","[\"cfunc<() -> Handle>\"]",",\"cfunc<() -> Handle>\":{\"parameters\":[],\"result\":\"Handle\"}",false);
    metadata("BadStruct","[]",",\"BadStruct\":{\"size\":8,\"alignment\":8,\"fields\":[{\"offset\":0,\"type\":\"Handle\"}]}",false);
    puts("incomplete declarations preserve identity and reject unknown-layout values");
    return 0;
}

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
    bool ok=frontend_run(&f,"cvar-invalid.oby",strdup(source)), found=false;
    for(size_t i=0;i<array_length(f.diag.entries);i++) if(strstr(((DiagEntry *)array_get(f.diag.entries,i))->message,reason)) found=true;
    if(ok || !found) {
        fprintf(stderr,"expected %s in %s\n",reason,source);
        for(size_t i=0;i<array_length(f.diag.entries);i++) fprintf(stderr,"%s\n",((DiagEntry *)array_get(f.diag.entries,i))->message);
        abort();
    }
    frontend_free(&f);
}
static void metadata(const char *parameters, const char *extra, bool accepted) {
    char text[2048],error[256];
    snprintf(text,sizeof text,"[{\"name\":\"probe\",\"symbol\":\"probe\",\"signature\":\"test\",\"parameters\":%s,\"result\":\"int\"%s}]",parameters,extra);
    struct json_value_s *json=json_parse(text,strlen(text)); assert(json);
    NativeForeign *foreign=native_foreign_read(NULL,json,error,sizeof error);
    if((foreign!=NULL)!=accepted) { fprintf(stderr,"metadata: %s (%s)\n",text,error); abort(); }
    native_foreign_free(foreign); free(json);
}
int main(void) {
    const char *decl="extern \"C\" \"libfixture.so\" { probe(int count, ...) -> int }\n";
    char source[4096];
#define REJECT(body,reason) do { snprintf(source,sizeof source,"%s%s",decl,body); rejects(source,reason); } while(0)
    REJECT("probe()","requires 1 to 64");
    snprintf(source,sizeof source,"%sprobe(1",decl);
    for(size_t i=0;i<64;i++) strcat(source,",1");
    strcat(source,")");rejects(source,"requires 1 to 64");
    REJECT("probe(\"bad\")","wrong type");
    REJECT("value := probe","must be called directly");
    REJECT("probe(1,\"bad\")","explicit C pointers");
    REJECT("probe(1,null)","explicit C pointers");
    REJECT("run := () { int[] xs=[1]; probe(1,xs) }","explicit C pointers");
    REJECT("VarPair := struct { int value }\nrun := () { VarPair p=[1]; probe(1,p) }","explicit C pointers");
    rejects("extern \"C\" \"libfixture.so\" { probe(...) -> int }","at least one fixed parameter");
    rejects("extern \"C\" \"libfixture.so\" { probe(int x, ..., int y) -> int }","final parameter");
    rejects("extern probe(int x, ...) -> int","require extern C");
    snprintf(source,sizeof source,"%srun := () { probe(1,true); probe(1,int8(-1)); probe(1,uint16(65535)); probe(1,byte(2)); probe(1,int(3)); probe(1,float(1)); probe(1,double(1)) }",decl);
    Frontend f; frontend_init(&f);f.natives=native_catalog();assert(frontend_run(&f,"cvar-dedup.oby",strdup(source)));
    size_t variants=0; bool integer=false,floating=false;
    for(size_t i=0;i<array_length(f.sema.source_natives);i++) {
        SourceNative *item=array_get(f.sema.source_natives,i);Type *type=item->declaration->type;
        if(type && type->c_variadic && type->param_count==2) {
            variants++;assert(type->c_fixed==1);
            integer |= type->params[1]==f.sema.types.int_type;
            floating |= type->params[1]==f.sema.types.double_type;
        }
    }
    assert(variants==2 && integer && floating);frontend_free(&f);
    NativeAbiType int_type={NATIVE_ABI_SIGNED,4,4,NULL,0,NULL},narrow={NATIVE_ABI_BOOL,1,1,NULL,0,NULL};
    const NativeAbiType *args[]={&int_type,&int_type}; NativeAbiFunction abi={2,args,&int_type};
    uint64_t a=native_abi_variadic_hash(&abi,1),b=native_abi_variadic_hash(&abi,2);
    assert(a && b && a!=b && a!=native_abi_hash(&abi));
    assert(!native_abi_variadic_hash(&abi,0) && !native_abi_variadic_hash(&abi,3));
    args[1]=&narrow;assert(!native_abi_variadic_hash(&abi,1));assert(native_abi_variadic_hash(&abi,2));
    metadata("[\"int\",\"double\"]",",\"variadic\":true,\"fixed_parameters\":1",true);
    metadata("[\"int\"]",",\"variadic\":true,\"fixed_parameters\":1",true);
    metadata("[\"int\"]",",\"variadic\":true",false);
    metadata("[\"int\"]",",\"variadic\":true,\"fixed_parameters\":0",false);
    metadata("[\"int\"]",",\"variadic\":true,\"fixed_parameters\":2",false);
    metadata("[\"int\"]",",\"variadic\":\"yes\",\"fixed_parameters\":1",false);
    metadata("[\"int\",\"float\"]",",\"variadic\":true,\"fixed_parameters\":1",false);
    metadata("[\"int\",\"bool\"]",",\"variadic\":true,\"fixed_parameters\":1",false);
    metadata("[\"int\",\"String\"]",",\"variadic\":true,\"fixed_parameters\":1",false);
    puts("C variadic diagnostics, promoted signature deduplication and metadata ABI checks pass");
    return 0;
}

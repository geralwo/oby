#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "bytecode/image.h"
#include "vm/vm.h"
#define CHECK(x) do { if (!(x)) { fprintf(stderr,"FAIL line %d: %s\n",__LINE__,#x); return 1; } } while (0)
int main(void) {
    Instruction truncated[] = {INSTR_ABC(OP_MOVEN_WIDE,256,0,0)};
    CHECK(!bytecode_validate(truncated,1));
    Instruction invalid[] = {INSTR_ABC(OP_MOVEN_WIDE,0,0,0),WIDE_PAYLOAD(256,1),INSTR_ABC(OP_HALT,0,0,0)};
    CHECK(!bytecode_validate(invalid,3));
    Instruction branch[] = {INSTR_ABX(OP_JMP,0,1),INSTR_ABC(OP_MOVEN_WIDE,0,0,0),WIDE_PAYLOAD(256,0),0};
    CHECK(!bytecode_validate(branch,4));
    branch[0]=INSTR_ABX(OP_JMP,0,2); CHECK(bytecode_validate(branch,4));
    Function *f=function_new("wide bytecode");CHECK(f); f->frame_size=620;
    function_add_const(f,const_int(42));
    Instruction words[]={
        INSTR_ABC(OP_ZERO_WIDE,0,0,0),WIDE_PAYLOAD(256,0),
        INSTR_ABXN(OP_LOADK,255,0,KIND_BYTE),
        INSTR_ABC(OP_MOVEN_WIDE,256,0,0),WIDE_PAYLOAD(256,0),
        INSTR_ABC(OP_EQPACKED_WIDE,512,0,256),WIDE_PAYLOAD(256,0),
        INSTR_ABC(OP_ADDRLOCAL,600,0,0),
        INSTR_ABC(OP_LOADREF_WIDE,256,600,0),WIDE_PAYLOAD(256,0),
        INSTR_ABC(OP_STOREREF_WIDE,600,256,0),WIDE_PAYLOAD(256,0),
        INSTR_ABC(OP_SETGLOBAL_WIDE,256,0,0),WIDE_PAYLOAD(256,0),
        INSTR_ABC(OP_GETGLOBAL_WIDE,0,0,0),WIDE_PAYLOAD(256,0),
        INSTR_ABC(OP_HALT,0,0,0)};
    size_t count=sizeof words/sizeof *words;
    CHECK(bytecode_validate(words,count));
    for(size_t i=0;i<count;i++)function_emit(f,words[i]);
    VM vm;vm_init(&vm,256,NULL);CHECK(vm_run(&vm,f)==0);
    int32_t equal;memcpy(&equal,vm.stack+512,4);
    CHECK(equal==1 && vm.stack[255]==42 && vm.stack[511]==42 && vm.globals[255]==42);
    vm_free(&vm);
    size_t size;unsigned char *bytes=image_write(&f,1,0,256,&size);CHECK(bytes);
    Image image;CHECK(image_load(bytes,size,&image));
    CHECK(image.entry->code_len==count);image_free(&image);
    for(size_t n=0;n<size;n++){CHECK(!image_load(bytes,n,&image));}
    free(bytes);
    /* Payload bits can resemble a native call. No consumer may treat them as one. */
    f->code[1]=WIDE_PAYLOAD(UINT32_C(0xff000000)|OP_CALLNATIVE,0);
    CHECK(bytecode_validate(f->code,f->code_len));
    bytes=image_write(&f,1,0,256,&size);CHECK(bytes && image_load(bytes,size,&image));
    image_free(&image);free(bytes);
    function_free(f);ob_free((Obj*)f);
    /* TEST skips both words of the wide instruction, never landing in payload. */
    f=function_new("wide skip");CHECK(f);f->frame_size=16;
    function_add_const(f,const_int(1));function_emit(f,INSTR_ABXN(OP_LOADK,0,0,KIND_INT32));
    function_emit(f,INSTR_ABCN(OP_TEST_WIDE_SKIP,0,0,0,KIND_INT32));
    function_emit(f,INSTR_ABC(OP_ZERO_WIDE,0,0,0));function_emit(f,WIDE_PAYLOAD(8,0));
    function_emit(f,INSTR_ABC(OP_HALT,0,0,0));CHECK(bytecode_validate(f->code,f->code_len));
    vm_init(&vm,0,NULL);CHECK(vm_run(&vm,f)==0);memcpy(&equal,vm.stack,4);CHECK(equal==1);
    vm_free(&vm);function_free(f);ob_free((Obj*)f);
    Object *object=object_new(70016);CHECK(object);
    int32_t sentinel=99;memcpy(object_data(object)+70000,&sentinel,4);
    f=function_new("wide object offsets");CHECK(f);f->frame_size=24;
    Instruction object_code[]={INSTR_ABXN(OP_GETGLOBAL,0,0,8),INSTR_ABC(OP_GETFIELD_WIDE,8,0,0),WIDE_PAYLOAD(4,70000),INSTR_ABC(OP_SETFIELD_WIDE,0,0,8),WIDE_PAYLOAD(4,70004),INSTR_ABC(OP_HALT,0,0,0)};
    for(size_t i=0;i<sizeof object_code/sizeof *object_code;i++)function_emit(f,object_code[i]);
    vm_init(&vm,sizeof object,NULL);memcpy(vm.globals,&object,sizeof object);CHECK(vm_run(&vm,f)==0);
    memcpy(&equal,object_data(object)+70004,4);CHECK(equal==99);
    vm_free(&vm);object_free(object);function_free(f);ob_free((Obj*)f);
    puts("wide bytecode: copies, refs, globals, image roundtrip, truncation and instruction boundaries");return 0;
}

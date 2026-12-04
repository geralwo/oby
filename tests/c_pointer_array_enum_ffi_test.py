"""C enum representations and inline arrays of typed pointers use ordinary packed storage."""
from pathlib import Path
import os,shutil,subprocess,sys,tempfile
root=Path(__file__).resolve().parents[1]
oby=Path(os.environ.get('OBY_TEST_EXECUTABLE',root/'build/oby')).resolve()
clang_path=Path(os.environ.get('OBY_LIBCLANG_PYTHON_PATH',root/'build/native-tools'))
with tempfile.TemporaryDirectory(prefix='pointer-enum-',dir=root/'build') as temporary:
    work=Path(temporary);header=work/'fixture.h'
    header.write_text('''
typedef enum Mode { MODE_NONE=0, MODE_HIGH=0x80000000u, MODE_MAX=0xffffffffu, MODE_ALIAS=0x80000000u } Mode;
typedef enum Signed { SIGNED_NEGATIVE=-1, SIGNED_ZERO=0, SIGNED_POSITIVE=1 } Signed;
typedef enum Wide { WIDE_ZERO=0, WIDE_MAX=0xffffffffffffffffULL } Wide;
typedef struct PointerPack { void *data[3]; Mode kind; Signed state; } PointerPack;
typedef PointerPack (*PackFn)(PointerPack);
typedef Mode (*ModeFn)(Mode);
Mode mode_none(void);
Mode mode_high(void);
Mode mode_max(void);
Mode mode_alias(void);
Signed signed_zero(void);
Signed signed_negative(void);
Wide wide_max(void);
void *marker(int which);
PointerPack echo_pack(PointerPack value);
PointerPack apply_pack(PointerPack value, PackFn operation);
Mode echo_mode(Mode value);
Signed echo_signed(Signed value);
Wide echo_wide(Wide value);
Mode apply_mode(Mode value, ModeFn operation);
void write_pack(PointerPack *pack, void *first, void *second, void *third);
int check_pack(PointerPack value, void *first, void *second, void *third);
int check_arguments(const char *const *values, int count);
''')
    source=work/'fixture.c';source.write_text('''#include "fixture.h"
#include <string.h>
#include <stddef.h>
_Static_assert(sizeof(Mode)==4 && _Alignof(Mode)==4,"enum ABI");
_Static_assert(sizeof(PointerPack)==32 && offsetof(PointerPack,kind)==24 && offsetof(PointerPack,state)==28,"pointer array layout");
Mode mode_none(void) { return MODE_NONE; }
Mode mode_high(void) { return MODE_HIGH; }
Mode mode_max(void) { return MODE_MAX; }
Mode mode_alias(void) { return MODE_ALIAS; }
Signed signed_zero(void) { return SIGNED_ZERO; }
Signed signed_negative(void) { return SIGNED_NEGATIVE; }
Wide wide_max(void) { return WIDE_MAX; }
static int markers[3];
void *marker(int which) { return &markers[which]; }
PointerPack echo_pack(PointerPack value) { return value; }
PointerPack apply_pack(PointerPack value,PackFn operation) { return operation(value); }
Mode echo_mode(Mode value) { return value; }
Signed echo_signed(Signed value) { return value; }
Wide echo_wide(Wide value) { return value; }
Mode apply_mode(Mode value,ModeFn operation) { return operation(value); }
void write_pack(PointerPack *pack,void *first,void *second,void *third) { pack->data[0]=first;pack->data[1]=second;pack->data[2]=third;pack->kind=MODE_HIGH;pack->state=SIGNED_NEGATIVE; }
int check_pack(PointerPack value,void *first,void *second,void *third) { return value.data[0]==first && value.data[1]==second && value.data[2]==third && value.kind==MODE_HIGH && value.state==SIGNED_NEGATIVE; }
int check_arguments(const char *const *values,int count) { return count==3 && !strcmp(values[0],"-x") && !strcmp(values[1],"c") && !strcmp(values[2],"-std=c17"); }
''')
    library=work/'libpointerenum.so';subprocess.run(['gcc','-std=c17','-shared','-fPIC',str(source),'-o',str(library)],check=True)
    package=work/'package'
    command=[sys.executable,str(root/'tools/bindgen.py'),'--header',str(header),'--library',str(library),'--output',str(package),'--namespace','PointerApi','--clang-python-path',str(clang_path)]
    subprocess.run(command,check=True,stdout=subprocess.DEVNULL)
    bindings=(package/'bindings.oby').read_text();assert 'struct ref<void>[3]' in bindings and 'uint(4294967295)' in bindings and 'uint64(18446744073709551615)' in bindings and 'MODE_ALIAS = uint(2147483648)' in bindings
    entry=work/'main.oby';entry.write_text('''use "package/bindings.oby"
type PackOperation = (PointerApi::PointerPack) -> PointerApi::PointerPack
type ModeOperation = (PointerApi::Mode) -> PointerApi::Mode
identity_pack := (PointerApi::PointerPack value) -> PointerApi::PointerPack { return value }
identity_mode := (PointerApi::Mode value) -> PointerApi::Mode { return value }
Arguments := struct ref<byte>[3]
run := () {
    first := 42
    second := 7
    a := PointerApi::marker(0)
    b := PointerApi::marker(1)
    c := PointerApi::marker(2)
    PointerApi::PointerPack pack=[[a,b,c],PointerApi::mode_none(),PointerApi::signed_zero()]
    PointerApi::write_pack(ref pack,a,b,c)
    assert(PointerApi::check_pack(pack,a,b,c) == 1)
    assert(PointerApi::echo_mode(PointerApi::mode_max()) == PointerApi::mode_max())
    assert(PointerApi::echo_signed(PointerApi::signed_negative()) == PointerApi::signed_negative())
    assert(PointerApi::echo_wide(PointerApi::wide_max()) == PointerApi::wide_max())
    assert(PointerApi::mode_high() == PointerApi::mode_alias())
    pack.data[1]=a
    assert(pack.data[0] == a and pack.data[1] == a and pack.data[2] == c)
    copied := PointerApi::echo_pack(pack)
    callback := Callback<PackOperation>(identity_pack)
    copied = PointerApi::apply_pack(copied,callback.pointer())
    assert(copied.kind == PointerApi::mode_high() and copied.state == PointerApi::signed_negative())
    mode_callback := Callback<ModeOperation>(identity_mode)
    assert(PointerApi::apply_mode(PointerApi::mode_high(),mode_callback.pointer()) == PointerApi::mode_high())
    Arguments arguments=["-x".to_cstr(),"c".to_cstr(),"-std=c17".to_cstr()]
    assert(PointerApi::check_arguments(ref arguments[0],3) == 1)
}
run()
print("pointer arrays and enums ok\n")
''')
    def run(*arguments,executable=oby):
        result=subprocess.run([str(executable),*map(str,arguments)],cwd=work,capture_output=True,timeout=60)
        assert result.returncode==0,(arguments,result.stdout,result.stderr)
        return result.stdout
    run('-check',entry); assert run(entry)==b'pointer arrays and enums ok\n'
    emitted=work/'emitted.oby';emitted.write_bytes(run('-emit',entry));assert run(emitted)==b'pointer arrays and enums ok\n'
    output=work/'output';output.mkdir();run('--compile',entry,output/'pointer-enum.obc');run('--bundle',entry,output/'pointer-enum-app')
    relocated=work/'relocated';shutil.copytree(output,relocated);shutil.rmtree(package);library.unlink()
    assert run('--run-bytecode',relocated/'pointer-enum.obc')==b'pointer arrays and enums ok\n'
    assert run(executable=relocated/'pointer-enum-app')==b'pointer arrays and enums ok\n'
print('C pointer arrays, enums, callbacks, argv storage, constant indexing, native writes and artifacts pass')

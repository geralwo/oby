"""Declared incomplete identities retain their C pointers through source and artifacts."""
from pathlib import Path
import os,shutil,subprocess,sys,tempfile
root=Path(__file__).resolve().parents[1]
oby=Path(os.environ.get('OBY_TEST_EXECUTABLE',root/'build/oby')).resolve()
clang_path=Path(os.environ.get('OBY_LIBCLANG_PYTHON_PATH',root/'build/native-tools'))
with tempfile.TemporaryDirectory(prefix='incomplete-',dir=root/'build') as temporary:
    work=Path(temporary)
    header=work/'fixture.h';header.write_text('''
typedef struct FirstImpl *First;
typedef struct SecondImpl *Second;
typedef First (*HandleFn)(First);
typedef struct { First first; Second second; } Handles;
First create_first(int value);
Second create_second(int value);
void close_first(First value);
void close_second(Second value);
int read_first(First value);
int read_second(Second value);
First visit_first(First value, HandleFn operation);
Handles exchange(Handles handles);
void write_first(First value, First *slot);
''')
    source=work/'fixture.c';source.write_text('''#include "fixture.h"
#include <stdlib.h>
struct FirstImpl { int value; }; struct SecondImpl { int value; };
First create_first(int value) { First result=malloc(sizeof *result); if(result) result->value=value; return result; }
Second create_second(int value) { Second result=malloc(sizeof *result); if(result) result->value=value; return result; }
void close_first(First value) { free(value); } void close_second(Second value) { free(value); }
int read_first(First value) { return value->value; } int read_second(Second value) { return value->value; }
First visit_first(First value, HandleFn operation) { return operation(value); }
Handles exchange(Handles value) { return value; }
void write_first(First value, First *slot) { *slot=value; }
''')
    library=work/'libhandles.so';subprocess.run(['gcc','-std=c17','-shared','-fPIC',str(source),'-o',str(library)],check=True)
    package=work/'package'
    subprocess.run([sys.executable,str(root/'tools/bindgen.py'),'--header',str(header),'--library',str(library),'--output',str(package),'--namespace','HandlesApi','--clang-python-path',str(clang_path)],check=True,stdout=subprocess.DEVNULL)
    bindings=(package/'bindings.oby').read_text();assert 'type FirstImpl' in bindings and 'type SecondImpl' in bindings and 'type First = ref<FirstImpl>' in bindings
    types=work/'types.oby';types.write_text('use "package/bindings.oby"\ntype FirstAlias = HandlesApi::First\n')
    entry=work/'main.oby';entry.write_text('''use "types.oby"
type Visitor = (FirstAlias) -> FirstAlias
identity := (FirstAlias value) -> FirstAlias { return value }
run := () {
    first := HandlesApi::create_first(42)
    second := HandlesApi::create_second(7)
    assert(first != null and second != null)
    callback := Callback<Visitor>(identity)
    pointer := callback.pointer()
    assert(pointer(first) == first)
    assert(HandlesApi::visit_first(first,pointer) == first)
    assert(HandlesApi::read_first(first) == 42 and HandlesApi::read_second(second) == 7)
    HandlesApi::Handles pair=[first,second]
    result := HandlesApi::exchange(pair)
    assert(result.first == first and result.second == second)
    FirstAlias slot=null
    HandlesApi::write_first(first,ref slot)
    assert(slot == first)
    HandlesApi::close_second(second)
    HandlesApi::close_first(first)
    assert(callback.error() == "")
}
run()
print("incomplete handles ok\n")
''')
    def run(*arguments,executable=oby):
        result=subprocess.run([str(executable),*map(str,arguments)],cwd=work,capture_output=True,timeout=60)
        assert result.returncode==0,(arguments,result.stdout,result.stderr)
        return result.stdout
    run('-check',entry); assert run(entry)==b'incomplete handles ok\n'
    emitted=work/'emitted.oby';emitted.write_bytes(run('-emit',entry));assert run(emitted)==b'incomplete handles ok\n'
    output=work/'output';output.mkdir();run('--compile',entry,output/'handles.obc');run('--bundle',entry,output/'handles-app')
    relocated=work/'relocated';shutil.copytree(output,relocated);shutil.rmtree(package);library.unlink();types.unlink()
    assert run('--run-bytecode',relocated/'handles.obc')==b'incomplete handles ok\n'
    assert run(executable=relocated/'handles-app')==b'incomplete handles ok\n'
print('incomplete C handles, typed callbacks, pointer fields, nested pointers and relocated artifacts pass')

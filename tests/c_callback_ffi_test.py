"""C function pointers and owning Oby callback bridges across source/artifacts."""
from pathlib import Path
import os, shutil, subprocess, sys, tempfile
root=Path(__file__).resolve().parents[1]
oby=Path(os.environ.get('OBY_TEST_EXECUTABLE',root/'build/oby')).resolve()
clang_path=Path(os.environ.get('OBY_LIBCLANG_PYTHON_PATH',root/'build/native-tools'))
with tempfile.TemporaryDirectory(prefix='c-callback-',dir=root/'build') as temporary:
    work=Path(temporary)
    header=work/'fixture.h'
    header.write_text('''#include <stdbool.h>
typedef int (*NumberFn)(int);
typedef int (*PointerFn)(int *);
typedef double (*MixedFn)(signed char, unsigned char, unsigned short, int, unsigned int, long long, float, double, int);
typedef signed char (*SignedFn)(signed char);
typedef bool (*BoolFn)(bool);
typedef struct { float x; float y; } CallbackVector;
typedef CallbackVector (*VectorFn)(CallbackVector);
typedef struct { unsigned char tag; NumberFn operation; } CallbackHooks;
int invoke_number(NumberFn operation, int value);
double invoke_mixed(MixedFn operation);
int invoke_foreign(NumberFn operation, int value);
int invoke_foreign_pointer(PointerFn operation, int value);
signed char invoke_signed(SignedFn operation, signed char value);
bool invoke_bool(BoolFn operation, bool value);
CallbackVector invoke_vector(VectorFn operation, CallbackVector value);
NumberFn native_double(void);
NumberFn echo_pointer(NumberFn operation);
NumberFn null_pointer(void);
int invoke_hooks(CallbackHooks hooks, int value);
void save_pointer(NumberFn operation);
int invoke_saved(int value);
bool clear_pointer(NumberFn operation);
''')
    source=work/'fixture.c'
    source.write_text('''#include "fixture.h"
#include <pthread.h>
static NumberFn saved;
typedef struct { NumberFn operation; int value; int result; } ForeignCall;
static void *foreign_entry(void *input) { ForeignCall *call=input; call->result=call->operation(call->value); return 0; }
int invoke_foreign(NumberFn operation, int value) { ForeignCall call={operation,value,0}; pthread_t thread; if (pthread_create(&thread,0,foreign_entry,&call)) return -99; pthread_join(thread,0); return call.result; }
typedef struct { PointerFn operation; int value; int result; } PointerCall;
static void *foreign_pointer_entry(void *input) { PointerCall *call=input; call->result=call->operation(&call->value); return 0; }
int invoke_foreign_pointer(PointerFn operation, int value) { PointerCall call={operation,value,0}; pthread_t thread; if (pthread_create(&thread,0,foreign_pointer_entry,&call)) return -99; pthread_join(thread,0); return call.result; }
static int twice(int value) { return value*2; }
int invoke_number(NumberFn operation, int value) { return operation(value); }
double invoke_mixed(MixedFn operation) { return operation(-128,255,65535,-7,42,-10000000000LL,1.5f,2.25,99); }
signed char invoke_signed(SignedFn operation, signed char value) { return operation(value); }
bool invoke_bool(BoolFn operation, bool value) { return operation(value); }
CallbackVector invoke_vector(VectorFn operation, CallbackVector value) { return operation(value); }
NumberFn native_double(void) { return twice; }
NumberFn echo_pointer(NumberFn operation) { return operation; }
NumberFn null_pointer(void) { return 0; }
int invoke_hooks(CallbackHooks hooks, int value) { return hooks.operation(value)+hooks.tag; }
void save_pointer(NumberFn operation) { saved=operation; }
int invoke_saved(int value) { return saved(value); }
bool clear_pointer(NumberFn operation) { bool matches=saved==operation; saved=0; return matches; }
''')
    library=work/'libcallback.so'
    subprocess.run(['gcc','-std=c17','-O2','-fPIC','-shared','-pthread',str(source),'-o',str(library)],check=True)
    package=work/'package'
    subprocess.run([sys.executable,str(root/'tools/bindgen.py'),'--header',str(header),'--library',str(library),
                    '--output',str(package),'--namespace','Callbacks','--clang-python-path',str(clang_path)],check=True,stdout=subprocess.DEVNULL)
    bindings=(package/'bindings.oby').read_text()
    assert 'type NumberFn = cfunc<(int) -> int>' in bindings
    assert 'cfunc<(int) -> int> operation' in bindings
    entry=work/'main.oby'
    entry.write_text('''use "package/bindings.oby"
type NumberFn = (int) -> int
type SignedFn = (int8) -> int8
type BoolFn = (bool) -> bool
type MixedFn = (int8, byte, uint16, int, uint, int64, float, double, int) -> double
type PointerFn = (ref<int>) -> int
type VectorFn = (Callbacks::CallbackVector) -> Callbacks::CallbackVector
mixed_values := (int8 a, byte b, uint16 c, int d, uint e, int64 f, float g, double h, int i) -> double { assert(a == -128 and b == 255 and c == 65535 and d == -7 and e == 42 and f == -10000000000 and g == 1.5 and h == 2.25 and i == 99); return h }
double_number := (int value) -> int { return value * 2 }
identity_signed := (int8 value) -> int8 { return value }
negate_bool := (bool value) -> bool { return not value }
mutable_state := 99
read_mutable := (int value) -> int { return $mutable_state }
divide_zero := (int value) -> int { return value / (value - value) }
increment_pointer := (ref<int> value) -> int { value += 1; return value }
change_vector := (Callbacks::CallbackVector value) -> Callbacks::CallbackVector { value.y += 3.0; return value }
run := () {
    mixed := Callback<MixedFn>(mixed_values)
    assert(Callbacks::invoke_mixed(mixed.pointer()) == 2.25)
    callback := Callback<NumberFn>(double_number)
    cfunc<NumberFn> pointer = callback.pointer()
    assert(pointer != null and pointer(21) == 42)
    assert(callback.error() == "" and callback.trace() == "")
    assert(Callbacks::invoke_foreign(pointer, 21) == 42)
    assert(callback.error() == "")
    borrowed := Callback<PointerFn>(increment_pointer)
    assert(Callbacks::invoke_foreign_pointer(borrowed.pointer(), 41) == 42)
    assert(borrowed.error() == "")
    failed := Callback<NumberFn>(divide_zero)
    assert(Callbacks::invoke_foreign(failed.pointer(), 3) == 0)
    assert(failed.error().length > 0 and failed.trace().length > 0)
    unsafe := Callback<NumberFn>(read_mutable)
    assert(Callbacks::invoke_number(unsafe.pointer(), 1) == 99)
    assert(Callbacks::invoke_foreign(unsafe.pointer(), 1) == 0)
    assert(unsafe.error().length > 0)
    assert(callback.pointer() == pointer and Callbacks::echo_pointer(pointer) == pointer)
    assert(Callbacks::invoke_number(pointer, 21) == 42)
    Callbacks::NumberFn foreign_pointer = Callbacks::native_double()
    assert(foreign_pointer(21) == 42)
    assert(Callbacks::null_pointer() == null)
    cfunc<NumberFn> empty = null
    assert(empty == null)
    Callbacks::save_pointer(pointer)
    assert(Callbacks::invoke_saved(21) == 42)
    assert(Callbacks::clear_pointer(pointer))
    Callbacks::CallbackHooks hooks = [3, pointer]
    assert(Callbacks::invoke_hooks(hooks, 21) == 45)
    byte prefix = 173
    signed := Callback<SignedFn>(identity_signed)
    int8 small = Callbacks::invoke_signed(signed.pointer(), -128)
    byte suffix = 219
    assert(small == -128 and prefix == 173 and suffix == 219)
    boolean := Callback<BoolFn>(negate_bool)
    assert(not Callbacks::invoke_bool(boolean.pointer(), true))
    vector := Callback<VectorFn>(change_vector)
    Callbacks::CallbackVector input = [1.0, 2.0]
    output := Callbacks::invoke_vector(vector.pointer(), input)
    assert(output.x == 1.0 and output.y == 5.0 and input.y == 2.0)
    offset := 2
    operation := (int value) -> int { return value + offset }
    captured := Callback<NumberFn>(move operation)
    assert(Callbacks::invoke_number(captured.pointer(), 40) == 42)
    owned := [40]
    owned_operation := (int value) [move owned] -> int { return owned[0] + value }
    owned_callback := Callback<NumberFn>(move owned_operation)
    assert(Callbacks::invoke_number(owned_callback.pointer(), 2) == 42)
    assert(Callbacks::invoke_foreign(owned_callback.pointer(), 2) == 42)
    assert(owned_callback.error() == "")
    nested_operation := (int value) -> int { return Callbacks::invoke_number(Callbacks::native_double(), value) + 2 }
    nested := Callback<NumberFn>(nested_operation)
    assert(Callbacks::invoke_number(nested.pointer(), 20) == 42)
}
run()
print("C callbacks ok\\n")
''')
    def run(*arguments,executable=oby,success=True):
        result=subprocess.run([str(executable),*map(str,arguments)],cwd=work,capture_output=True,timeout=60)
        assert (result.returncode==0)==success,(arguments,result.stdout,result.stderr)
        return result.stdout if success else result.stderr
    run('-check',entry)
    assert run(entry)==b'C callbacks ok\n'
    emitted=work/'emitted.oby';emitted.write_bytes(run('-emit',entry));assert run(emitted)==b'C callbacks ok\n'
    for code,diagnostic in [
        ('type Fn = (int) -> int\nrun := () { cfunc<Fn> pointer = Callbacks::null_pointer(); pointer(1) }\nrun()',b'null C function pointer'),
        ('type Fn = (int) -> int\nbad := (int value) -> int { panic("callback failed"); return 0 }\nrun := () { callback := Callback<Fn>(bad); Callbacks::invoke_number(callback.pointer(), 1) }\nrun()',b'callback failed'),
    ]:
        bad=work/'bad.oby';bad.write_text('use "package/bindings.oby"\n'+code+'\n')
        assert diagnostic in run(bad,success=False)
    output=work/'output';output.mkdir()
    run('--compile',entry,output/'callbacks.obc');run('--bundle',entry,output/'callbacks-app')
    relocated=work/'relocated';shutil.copytree(output,relocated);shutil.rmtree(package);library.unlink()
    assert run('--run-bytecode',relocated/'callbacks.obc')==b'C callbacks ok\n'
    assert run(executable=relocated/'callbacks-app')==b'C callbacks ok\n'
    raylib_header=root/'build/raylib/raylib.h'
    raylib_library=root/'examples/games/FactionWars/vendor/raylib/lib/libraylib.so.6.2.0'
    if raylib_header.exists() and raylib_library.exists():
        command=[sys.executable,str(root/'tools/bindgen.py'),'--header',str(raylib_header),'--library',str(raylib_library),
                 '--output',str(work/'raylib'),'--namespace','Raylib','--clang-python-path',str(clang_path)]
        for name in ['SetSaveFileTextCallback','SaveFileText']: command+=['--function',name]
        subprocess.run(command,check=True,stdout=subprocess.DEVNULL)
        entry.write_text('''use "raylib/bindings.oby"
type SaveFn = (ref<byte>, ref<byte>) -> bool
save_text := (ref<byte> path, ref<byte> text) -> bool { return true }
run := () {
    callback := Callback<SaveFn>(save_text)
    Raylib::SetSaveFileTextCallback(callback.pointer())
    assert(Raylib::SaveFileText("callback-virtual-file".to_cstr(), "hello".to_cstr()))
    Raylib::SetSaveFileTextCallback(null)
    assert(callback.error() == "")
}
run()
''')
        run(entry); run('--compile',entry,output/'raylib-callback.obc'); run('--run-bytecode',output/'raylib-callback.obc')
        print('pinned raylib file callback registration, invocation and removal ok')
print('C callbacks ok (typed pointers, ABI returns, captures, retention, nested C calls, failures and relocated consumers)')

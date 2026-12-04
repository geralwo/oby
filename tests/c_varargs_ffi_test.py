"""C variadic declarations, default promotions and concrete per-call ABI imports."""
from pathlib import Path
import os, shutil, subprocess, sys, tempfile
root=Path(__file__).resolve().parents[1]
oby=Path(os.environ.get('OBY_TEST_EXECUTABLE',root/'build/oby')).resolve()
clang_path=Path(os.environ.get('OBY_LIBCLANG_PYTHON_PATH',root/'build/native-tools'))
with tempfile.TemporaryDirectory(prefix='cvar-ffi-',dir=root/'build') as temporary:
    work=Path(temporary);header=work/'fixture.h'
    header.write_text('''#include <stdbool.h>
typedef int (*NumberFn)(int);
typedef struct { float x; float y; } VarVector;
long long sum_ints(int count, ...);
double sum_doubles(int count, ...);
bool mixed_values(bool enabled, int marker, ...);
int zero_tail(int value, ...);
int fixed_values(bool enabled, signed char small, unsigned short wide, double fraction, ...);
int ordered(int first, ...);
int pointer_tail(int marker, ...);
const char *format_text(const char *format, ...);
VarVector change_vector(VarVector value, int marker, ...);
''')
    source=work/'fixture.c';source.write_text('''#include "fixture.h"
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
long long sum_ints(int count, ...) { va_list args; va_start(args,count); long long result=0; for (int i=0;i<count;i++) result+=va_arg(args,int); va_end(args); return result; }
double sum_doubles(int count, ...) { va_list args; va_start(args,count); double result=0; for (int i=0;i<count;i++) result+=va_arg(args,double); va_end(args); return result; }
bool mixed_values(bool enabled, int marker, ...) { va_list args; va_start(args,marker); bool ok=enabled && marker==42;
    int a=va_arg(args,int), b=va_arg(args,int), c=va_arg(args,int), d=va_arg(args,int);
    unsigned int e=va_arg(args,unsigned int); long long f=va_arg(args,long long); unsigned long long g=va_arg(args,unsigned long long);
    double h=va_arg(args,double), i=va_arg(args,double); const char *j=va_arg(args,const char *);
    ok=ok && a==1 && b==-128 && c==255 && d==65535 && e==4294967295U && f==-10000000000LL && g==UINT64_MAX && h==1.25 && i==0.1 && !strcmp(j,"hello"); va_end(args); return ok;
}
int fixed_values(bool enabled, signed char small, unsigned short wide, double fraction, ...) { return enabled && small==-7 && wide==65535 && fraction==1.25; }
int ordered(int first, ...) { va_list args; va_start(args,first); int second=va_arg(args,int), third=va_arg(args,int); va_end(args); return first*100+second*10+third; }
int zero_tail(int value, ...) { return value; }
int pointer_tail(int marker, ...) { va_list args; va_start(args,marker); int *number=va_arg(args,int *); NumberFn operation=va_arg(args,NumberFn); void *empty=va_arg(args,void *); *number+=1; int result=operation(*number)+(empty==0?marker:0); va_end(args); return result; }
const char *format_text(const char *format, ...) { static _Thread_local char buffer[2048]; va_list args; va_start(args,format); vsnprintf(buffer,sizeof buffer,format,args); va_end(args); return buffer; }
VarVector change_vector(VarVector value, int marker, ...) { va_list args; va_start(args,marker); value.x+=(float)va_arg(args,double); value.y+=(float)va_arg(args,int); va_end(args); return value; }
''')
    library=work/'libcvar.so';subprocess.run(['gcc','-std=c17','-O2','-fPIC','-shared',str(source),'-o',str(library)],check=True)
    package=work/'package'
    subprocess.run([sys.executable,str(root/'tools/bindgen.py'),'--header',str(header),'--library',str(library),'--output',str(package),'--namespace','Cvar','--clang-python-path',str(clang_path)],check=True,stdout=subprocess.DEVNULL)
    bindings=(package/'bindings.oby').read_text();assert 'sum_ints(int count, ...) -> int64' in bindings
    entry=work/'main.oby'
    entry.write_text('''use "package/bindings.oby"
type NumberFn = (int) -> int
double_number := (int value) -> int { return value*2 }
counter := 0
next_number := () -> int { $counter += 1; return $counter }
forward_ints := <Args...>(int count, Args... values) -> int64 { return Cvar::sum_ints(count, values...) }
run := () {
    assert(Cvar::sum_ints(3,10,int8(-2),uint16(65535)) == 65543)
    assert(Cvar::sum_ints(1,true) == 1)
    assert(Cvar::sum_ints(0) == 0)
    assert(Cvar::sum_doubles(3,float(1.25),double(2.5),float(-0.5)) == 3.25)
    assert(Cvar::mixed_values(true,42,true,int8(-128),byte(255),uint16(65535),uint(4294967295),int64(-10000000000),uint64(18446744073709551615),float(1.25),double(0.1),"hello".to_cstr()))
    assert(Cvar::zero_tail(42) == 42)
    truth := 2
    narrow := int8(-7)
    wide := uint16(65535)
    fraction := float(1.25)
    assert(Cvar::fixed_values(truth,narrow,wide,fraction) == 1)
    assert(Cvar::ordered(next_number(),next_number(),next_number()) == 123 and $counter == 3)
    number := 20
    callback := Callback<NumberFn>(double_number)
    ref<void> empty = null
    assert(Cvar::pointer_tail(7,ref number,callback.pointer(),empty) == 49)
    assert(number == 21)
    assert(String::from_cstr(Cvar::format_text("%i %.2f %s".to_cstr(),42,float(1.25),"ok".to_cstr())) == "42 1.25 ok")
    Cvar::VarVector before = [1.0,2.0]
    after := Cvar::change_vector(before,0,float(2.5),3)
    assert(after.x == 3.5 and after.y == 5.0 and before.x == 1.0)
}
run()
print("C varargs ok\\n")
''')
    entry.write_text(entry.read_text().replace('    assert(Cvar::zero_tail(42) == 42)','    assert(Cvar::zero_tail(42) == 42)\n    assert(forward_ints(3,1,2,3) == 6)\n    assert(Cvar::sum_ints(63,'+','.join(map(str,range(1,64)))+') == 2016)'))
    def run(*arguments,executable=oby):
        result=subprocess.run([str(executable),*map(str,arguments)],cwd=work,capture_output=True,timeout=60)
        assert result.returncode==0,(arguments,result.stdout,result.stderr)
        return result.stdout
    run('-check',entry); assert run(entry)==b'C varargs ok\n'
    emitted=work/'emitted.oby';emitted.write_bytes(run('-emit',entry)); assert run(emitted)==b'C varargs ok\n'
    output=work/'output';output.mkdir();run('--compile',entry,output/'varargs.obc');run('--bundle',entry,output/'varargs-app')
    relocated=work/'relocated';shutil.copytree(output,relocated);shutil.rmtree(package);library.unlink()
    assert run('--run-bytecode',relocated/'varargs.obc')==b'C varargs ok\n'
    assert run(executable=relocated/'varargs-app')==b'C varargs ok\n'
    raylib_header=root/'build/raylib/raylib.h'
    raylib_library=root/'examples/games/FactionWars/vendor/raylib/lib/libraylib.so.6.2.0'
    if raylib_header.exists() and raylib_library.exists():
        command=[sys.executable,str(root/'tools/bindgen.py'),'--header',str(raylib_header),'--library',str(raylib_library),
                 '--output',str(work/'raylib'),'--namespace','Raylib','--clang-python-path',str(clang_path)]
        for name in ['SetTraceLogCallback','SetTraceLogLevel','TraceLog','TextFormat']: command+=['--function',name]
        subprocess.run(command,check=True,stdout=subprocess.DEVNULL)
        entry.write_text('''use "raylib/bindings.oby"
type LogFn = (int, ref<byte>, CVaList) -> void
last_message := ""
log_message := (int level, ref<byte> format, CVaList args) { $last_message = CVarArgs::format(format,args) }
run := () {
    callback := Callback<LogFn>(log_message)
    Raylib::SetTraceLogLevel(0)
    Raylib::SetTraceLogCallback(callback.pointer())
    Raylib::TraceLog(3,"raylib %i %.2f %s".to_cstr(),42,float(1.25),"ok".to_cstr())
    Raylib::SetTraceLogCallback(null)
    assert($last_message == "raylib 42 1.25 ok" and callback.error() == "")
    first := String::from_cstr(Raylib::TextFormat("%i %.2f %s".to_cstr(),42,float(1.25),"ok".to_cstr()))
    second := String::from_cstr(Raylib::TextFormat("%llu".to_cstr(),uint64(18446744073709551615)))
    assert(first == "42 1.25 ok" and second == "18446744073709551615")
}
run()
''')
        run(entry); run('--compile',entry,output/'raylib-varargs.obc'); run('--run-bytecode',output/'raylib-varargs.obc')
        run('--bundle',entry,output/'raylib-varargs-app'); run(executable=output/'raylib-varargs-app')
        print('pinned raylib TraceLog/TextFormat execute direct C varargs and CVaList callbacks')
print('C varargs ABI ok (default promotions, pointers, zero tail, SSE/stack arguments, typed forwarding and relocated consumers)')

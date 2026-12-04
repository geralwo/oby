"""System V va_list copies, callback borrowing and owned formatted strings."""
from pathlib import Path
import os, shutil, subprocess, sys, tempfile
root=Path(__file__).resolve().parents[1]
oby=Path(os.environ.get('OBY_TEST_EXECUTABLE',root/'build/oby')).resolve()
clang_path=Path(os.environ.get('OBY_LIBCLANG_PYTHON_PATH',root/'build/native-tools'))
with tempfile.TemporaryDirectory(prefix='cva-ffi-',dir=root/'build') as temporary:
    work=Path(temporary); header=work/'fixture.h'
    header.write_text('''#include <stdarg.h>
typedef int (*LogFn)(const char *format, va_list args);
int invoke_basic(LogFn callback);
int invoke_overflow(LogFn callback);
int invoke_empty(LogFn callback);
int invoke_nul(LogFn callback);
int invoke_long(LogFn callback);
int invoke_foreign(LogFn callback);
int native_vlength(const char *format, va_list args);
int sum_three(const int values[3]);
''')
    source=work/'fixture.c';source.write_text('''#include "fixture.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static int emit(LogFn callback, const char *expected, const char *format, ...) {
    va_list args; va_start(args,format);
    int result=callback(format,args);
    char after[20000]; int count=vsnprintf(after,sizeof after,format,args); va_end(args);
    if (expected && (count<0 || strcmp(after,expected))) abort();
    return result;
}
int sum_three(const int values[3]) { return values[0]+values[1]+values[2]; }
int native_vlength(const char *format, va_list args) { va_list copy; va_copy(copy,args); int n=vsnprintf(0,0,format,copy); va_end(copy); return n; }
int invoke_basic(LogFn callback) { return emit(callback,"Loaded -17 textures in 1.25 sec: ok","Loaded %i textures in %.2f sec: %s",-17,1.25,"ok"); }
int invoke_overflow(LogFn callback) { return emit(callback,"1 2 3 4 5 6 7 8 9 | 1.0 2.0 3.0 4.0 5.0 6.0 7.0 8.0 9.0 | 10","%d %d %d %d %d %d %d %d %d | %.1f %.1f %.1f %.1f %.1f %.1f %.1f %.1f %.1f | %lld",1,2,3,4,5,6,7,8,9,1.0,2.0,3.0,4.0,5.0,6.0,7.0,8.0,9.0,10LL); }
int invoke_empty(LogFn callback) { return emit(callback,"no arguments","no arguments"); }
int invoke_nul(LogFn callback) { return emit(callback,0,"a%cb",0); }
int invoke_long(LogFn callback) { return emit(callback,0,"%12000d",42); }
static void *foreign_entry(void *input) { LogFn callback=*(LogFn *)input; int result=invoke_basic(callback); return (void *)(long)result; }
int invoke_foreign(LogFn callback) { pthread_t thread; void *result; if (pthread_create(&thread,0,foreign_entry,&callback)) return -99; pthread_join(thread,&result); return (int)(long)result; }
''')
    library=work/'libcva.so';subprocess.run(['gcc','-std=c17','-O2','-fPIC','-shared','-pthread',str(source),'-o',str(library)],check=True)
    package=work/'package'
    subprocess.run([sys.executable,str(root/'tools/bindgen.py'),'--header',str(header),'--library',str(library),'--output',str(package),'--namespace','Cva','--clang-python-path',str(clang_path)],check=True,stdout=subprocess.DEVNULL)
    bindings=(package/'bindings.oby').read_text();assert 'CVaList' in bindings and '__va_list_tag' not in bindings
    invalid=work/'invalid.h'; invalid.write_text('#include <stdarg.h>\nstruct Bad { va_list state; }; struct Bad bad(struct Bad value);\n')
    rejected=subprocess.run([sys.executable,str(root/'tools/bindgen.py'),'--header',str(invalid),'--library',str(library),
                            '--output',str(work/'rejected'),'--clang-python-path',str(clang_path)],capture_output=True,text=True)
    assert rejected.returncode and 'va_list storage' in rejected.stderr and not (work/'rejected').exists()
    entry=work/'main.oby'
    entry.write_text('''use "package/bindings.oby"
type LogFn = (ref<byte>, CVaList) -> int
last_message := ""
copy_arguments := (ref<byte> format, CVaList args) -> String { return CVarArgs::format(format,args) }
remember_message := (ref<byte> format, CVaList args) -> int {
    first := copy_arguments(format,args)
    second := copy_arguments(format,args)
    assert(first == second and Cva::native_vlength(format,args) == first.length)
    $last_message = move first
    return second.length
}
length_only := (ref<byte> format, CVaList args) -> int { return CVarArgs::format(format,args).length }
run := () {
    values := [1,2,3]
    assert(Cva::sum_three(values[0]) == 6)
    callback := Callback<LogFn>(remember_message)
    assert(Cva::invoke_basic(callback.pointer()) == 35)
    assert($last_message == "Loaded -17 textures in 1.25 sec: ok")
    assert(Cva::invoke_overflow(callback.pointer()) == 60)
    assert($last_message == "1 2 3 4 5 6 7 8 9 | 1.0 2.0 3.0 4.0 5.0 6.0 7.0 8.0 9.0 | 10")
    assert(Cva::invoke_empty(callback.pointer()) == 12)
    assert($last_message == "no arguments")
    assert(Cva::invoke_nul(callback.pointer()) == 3)
    assert($last_message == "a\\x00b")
    assert(Cva::invoke_long(callback.pointer()) == 12000)
    assert($last_message.length == 12000)
    remote := Callback<LogFn>(length_only)
    assert(Cva::invoke_foreign(remote.pointer()) == 35)
    assert(remote.error() == "")
}
run()
assert(last_message.length == 12000)
print("CVaList ok\\n")
''')
    def run(*arguments,executable=oby):
        result=subprocess.run([str(executable),*map(str,arguments)],cwd=work,capture_output=True,timeout=60)
        assert result.returncode==0,(arguments,result.stdout,result.stderr)
        return result.stdout
    run('-check',entry); assert run(entry)==b'CVaList ok\n'
    emitted=work/'emitted.oby';emitted.write_bytes(run('-emit',entry));assert run(emitted)==b'CVaList ok\n'
    output=work/'output';output.mkdir();run('--compile',entry,output/'cva.obc');run('--bundle',entry,output/'cva-app')
    relocated=work/'relocated';shutil.copytree(output,relocated);shutil.rmtree(package);library.unlink()
    assert run('--run-bytecode',relocated/'cva.obc')==b'CVaList ok\n'
    assert run(executable=relocated/'cva-app')==b'CVaList ok\n'
    raylib_header=root/'build/raylib/raylib.h'
    raylib_library=root/'examples/games/FactionWars/vendor/raylib/lib/libraylib.so.6.2.0'
    if raylib_header.exists() and raylib_library.exists():
        import re
        dynamic=subprocess.check_output(['readelf','-d',str(raylib_library)],text=True)
        soname=re.search(r'\(SONAME\).*?\[([^]]+)\]',dynamic)
        dependencies=work/'raylib-deps';dependencies.mkdir()
        copied=dependencies/(soname.group(1) if soname else raylib_library.name)
        shutil.copy2(raylib_library,copied)
        oracle_header=work/'raylog.h'
        oracle_header.write_text(f'#include "{raylib_header}"\ntypedef TraceLogCallback OracleLogFn;\nvoid install_log(OracleLogFn callback);\nvoid emit_log(void);\nvoid emit_log_foreign(void);\nvoid clear_log(void);\n')
        oracle_source=work/'raylog.c'
        oracle_source.write_text('''#include "raylog.h"
#include <pthread.h>
void install_log(OracleLogFn callback) { SetTraceLogLevel(LOG_ALL); SetTraceLogCallback(callback); }
void emit_log(void) { TraceLog(LOG_INFO,"raylib %i %.2f %s",42,1.25,"ok"); }
static void *emit_foreign(void *unused) { (void)unused; emit_log(); return 0; }
void emit_log_foreign(void) { pthread_t thread; if (!pthread_create(&thread,0,emit_foreign,0)) pthread_join(thread,0); }
void clear_log(void) { SetTraceLogCallback(0); }
''')
        oracle_library=work/'libraylog.so'
        subprocess.run(['gcc','-std=c17','-O2','-fPIC','-shared','-pthread',str(oracle_source),str(copied),
                        '-Wl,-rpath,'+str(dependencies),'-o',str(oracle_library)],check=True)
        subprocess.run([sys.executable,str(root/'tools/bindgen.py'),'--header',str(oracle_header),'--library',str(oracle_library),
                        '--output',str(work/'raylog'),'--namespace','Raylog','--clang-python-path',str(clang_path)],check=True,stdout=subprocess.DEVNULL)
        entry.write_text('''use "raylog/bindings.oby"
type LogFn = (int, ref<byte>, CVaList) -> void
last_message := ""
log_message := (int level, ref<byte> format, CVaList args) { $last_message = CVarArgs::format(format,args) }
foreign_message := (int level, ref<byte> format, CVaList args) { copy := CVarArgs::format(format,args) }
run := () {
    callback := Callback<LogFn>(log_message)
    Raylog::install_log(callback.pointer())
    Raylog::emit_log()
    Raylog::clear_log()
    assert($last_message == "raylib 42 1.25 ok" and callback.error() == "")
    remote := Callback<LogFn>(foreign_message)
    Raylog::install_log(remote.pointer())
    Raylog::emit_log_foreign()
    Raylog::clear_log()
    assert(remote.error() == "")
}
run()
''')
        run(entry); run('--compile',entry,output/'raylog.obc'); run('--run-bytecode',output/'raylog.obc')
        print('pinned raylib TraceLog va_list callback formats on source and foreign threads')
print('CVaList ABI ok (GP/SSE/overflow areas, repeatable copies, owned bytes/NULs, foreign entry and relocated consumers)')

"""C-oracle coverage for the native bool ABI, generated bindings and artifacts."""
from pathlib import Path
import os
import shutil
import subprocess
import sys
import tempfile

root = Path(__file__).resolve().parents[1]
oby = Path(os.environ.get('OBY_TEST_EXECUTABLE', root / 'build/oby')).resolve()
with tempfile.TemporaryDirectory(prefix='bool-ffi-', dir=root / 'build') as temporary:
    work = Path(temporary)
    header = work / 'fixture.h'
    header.write_text('''#include <stdbool.h>
typedef struct { unsigned char prefix; bool active; int count; bool visible; double weight; } BoolRecord;
bool echo_bool(bool value);
int many_bools(bool a, bool b, bool c, bool d, bool e, bool f, bool g, bool h, bool i);
BoolRecord change_record(BoolRecord record, bool active, bool visible);
int inspect_record(BoolRecord record);
int representation(bool *value);
void store_bool(bool *value, bool input);
void raw_store(bool *value);
double nonfinite(int which);
''')
    source = work / 'fixture.c'
    source.write_text('''#include "fixture.h"
#include <stddef.h>
#include <math.h>
_Static_assert(sizeof(bool) == 1 && _Alignof(bool) == 1, "target bool ABI");
_Static_assert(offsetof(BoolRecord, active) == 1 && offsetof(BoolRecord, count) == 4 &&
               offsetof(BoolRecord, visible) == 8 && offsetof(BoolRecord, weight) == 16 &&
               sizeof(BoolRecord) == 24, "target mixed struct ABI");
bool echo_bool(bool value) { return value; }
int many_bools(bool a, bool b, bool c, bool d, bool e, bool f, bool g, bool h, bool i) {
    return a + 2*b + 4*c + 8*d + 16*e + 32*f + 64*g + 128*h + 256*i;
}
BoolRecord change_record(BoolRecord record, bool active, bool visible) {
    record.active = active; record.visible = visible; record.count += 2; return record;
}
int inspect_record(BoolRecord record) {
    return record.prefix == 173 && record.active && record.count == 42 && !record.visible && record.weight == 2.5;
}
int representation(bool *value) { return *(unsigned char *)value; }
void store_bool(bool *value, bool input) { *value = input; }
void raw_store(bool *value) { *(unsigned char *)value = 7; }
double nonfinite(int which) { return which ? INFINITY : NAN; }
''')
    library = work / 'libboolfixture.so'
    subprocess.run(['gcc', '-std=c17', '-O2', '-fPIC', '-shared', str(source), '-o', str(library)], check=True)
    clang_path = Path(os.environ.get('OBY_LIBCLANG_PYTHON_PATH', root / 'build/native-tools'))
    package = work / 'package'
    subprocess.run([sys.executable, str(root / 'tools/bindgen.py'), '--header', str(header),
                    '--library', str(library), '--output', str(package),
                    '--clang-python-path', str(clang_path)], check=True, stdout=subprocess.DEVNULL)
    generated = (package / 'bindings.oby').read_text()
    assert 'echo_bool(bool value) -> bool' in generated
    assert 'bool active' in generated and 'bool visible' in generated
    entry = work / 'main.oby'
    entry.write_text('''use "package/bindings.oby"
run := () {
    bool value = 256
    assert(representation(value) == 1)
    assert(echo_bool(value) and echo_bool(-256) and echo_bool(0.25))
    assert(not echo_bool(0))
    assert(many_bools(true,false,true,false,true,false,true,false,true) == 341)
    BoolRecord before = [173, false, 40, true, 2.5]
    after := change_record(before, 256, 0)
    assert(inspect_record(after))
    assert(not before.active and before.visible and before.count == 40)
    store_bool(value, false)
    assert(not value and representation(value) == 0)
    store_bool(value, -0.5)
    assert(value and representation(value) == 1)
    raw_store(value)
    assert(int(value) == 1 and echo_bool(value))
    assert(bool(nonfinite(0)) and bool(nonfinite(1)))
    bool nan = nonfinite(0)
    assert(nan)
}
run()
print("bool ffi ok\\n")
''')

    def run(*args, executable=oby):
        result = subprocess.run([str(executable), *map(str, args)], cwd=work,
                                capture_output=True, timeout=60)
        assert result.returncode == 0, (args, result.stdout, result.stderr)
        return result.stdout

    assert run('-check', entry) == b''
    assert run(entry) == b'bool ffi ok\n'
    emitted = work / 'emitted.oby'
    emitted.write_bytes(run('-emit', entry))
    assert run(emitted) == b'bool ffi ok\n'
    output = work / 'output'
    output.mkdir()
    run('--compile', entry, output / 'bool.obc')
    run('--bundle', entry, output / 'bool-app')
    relocated = work / 'relocated'
    shutil.copytree(output, relocated)
    shutil.rmtree(package)
    library.unlink()
    assert run('--run-bytecode', relocated / 'bool.obc') == b'bool ffi ok\n'
    assert run(executable=relocated / 'bool-app') == b'bool ffi ok\n'
print('native bool C ABI ok (scalars, mixed layouts, pointers, overflow arguments, normalization and relocated artifacts)')

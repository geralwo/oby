"""Signed-byte C oracle, generated declarations and relocated consumers."""
from pathlib import Path
import os
import shutil
import subprocess
import sys
import tempfile

root = Path(__file__).resolve().parents[1]
oby = Path(os.environ.get('OBY_TEST_EXECUTABLE', root / 'build/oby')).resolve()
clang_path = Path(os.environ.get('OBY_LIBCLANG_PYTHON_PATH', root / 'build/native-tools'))
with tempfile.TemporaryDirectory(prefix='int8-ffi-', dir=root / 'build') as temporary:
    work = Path(temporary)
    header = work / 'fixture.h'
    header.write_text('''#include <stdbool.h>
typedef signed char SignedByte;
typedef struct { unsigned char tag; SignedByte index; bool enabled; double weight; } IndexRecord;
SignedByte echo_index(SignedByte value);
char echo_char(char value);
int text_byte(const char *text);
SignedByte many_indices(SignedByte a, SignedByte b, SignedByte c, SignedByte d, SignedByte e, SignedByte f, SignedByte g, SignedByte h, SignedByte i);
IndexRecord change_record(IndexRecord record, SignedByte index);
void update_indices(SignedByte *indices, int count);
SignedByte read_index(SignedByte *indices, int index);
int index_alignment(SignedByte *index);
''')
    source = work / 'fixture.c'
    source.write_text('''#include "fixture.h"
#include <stddef.h>
#include <stdint.h>
_Static_assert(sizeof(SignedByte) == 1 && _Alignof(SignedByte) == 1, "target signed-byte ABI");
_Static_assert(offsetof(IndexRecord, index) == 1 && offsetof(IndexRecord, enabled) == 2 &&
               offsetof(IndexRecord, weight) == 8 && sizeof(IndexRecord) == 16, "mixed layout");
SignedByte echo_index(SignedByte value) { return value; }
char echo_char(char value) { return value; }
int text_byte(const char *text) { return (unsigned char)text[0]; }
SignedByte many_indices(SignedByte a, SignedByte b, SignedByte c, SignedByte d, SignedByte e, SignedByte f, SignedByte g, SignedByte h, SignedByte i) {
    return (SignedByte)(a + b + c + d + e + f + g + h + i);
}
IndexRecord change_record(IndexRecord record, SignedByte index) { record.index = index; return record; }
void update_indices(SignedByte *indices, int count) { for (int i = 0; i < count; i++) indices[i] += 1; }
SignedByte read_index(SignedByte *indices, int index) { return indices[index]; }
int index_alignment(SignedByte *index) { return (int)((uintptr_t)index % _Alignof(SignedByte)); }
''')
    library = work / 'libindices.so'
    subprocess.run(['gcc', '-std=c17', '-O2', '-fPIC', '-shared', str(source), '-o', str(library)], check=True)

    def generate(header, library, output):
        subprocess.run([sys.executable, str(root / 'tools/bindgen.py'), '--header', str(header),
                        '--library', str(library), '--output', str(output),
                        '--clang-python-path', str(clang_path)], check=True, stdout=subprocess.DEVNULL)

    def run(*args, executable=oby):
        result = subprocess.run([str(executable), *map(str, args)], cwd=work,
                                capture_output=True, timeout=60)
        assert result.returncode == 0, (args, result.stdout, result.stderr)
        return result.stdout

    package = work / 'package'
    generate(header, library, package)
    bindings = (package / 'bindings.oby').read_text()
    assert 'echo_index(int8 value) -> int8' in bindings
    assert 'echo_char(int8 value) -> int8' in bindings
    assert 'text_byte(ref<byte> text)' in bindings
    assert 'int8 index' in bindings and 'ref<int8> indices' in bindings
    entry = work / 'main.oby'
    entry.write_text('''use "package/bindings.oby"
run := () {
    byte prefix = 173
    int8 value = -128
    byte suffix = 219
    assert(echo_index(value) == -128 and echo_index(127) == 127)
    assert(many_indices(-128,1,2,3,4,5,6,7,8) == -92)
    assert(echo_char(-128) == -128 and echo_char(127) == 127)
    assert(text_byte("A".to_cstr()) == 65)
    assert(index_alignment(value) == 0)
    assert(read_index(value, 0) == -128)
    update_indices(value, 1)
    assert(value == -127 and prefix == 173 and suffix == 219)
    IndexRecord before = [173, -128, true, 2.5]
    after := change_record(before, 127)
    assert(after.index == 127 and after.tag == 173 and after.enabled and after.weight == 2.5)
    assert(before.index == -128)
    int8[] indices = [0, -128, 127]
    update_indices(indices[0], indices.length)
    assert(indices[0] == 1 and indices[1] == -127 and indices[2] == -128)
    assert(read_index(indices[0], 1) == -127)
}
run()
print("int8 ffi ok\\n")
''')
    run('-check', entry)
    assert run(entry) == b'int8 ffi ok\n'
    emitted = work / 'emitted.oby'
    emitted.write_bytes(run('-emit', entry))
    assert run(emitted) == b'int8 ffi ok\n'
    output = work / 'output'
    output.mkdir()
    run('--compile', entry, output / 'indices.obc')
    run('--bundle', entry, output / 'indices-app')
    relocated = work / 'relocated'
    shutil.copytree(output, relocated)
    shutil.rmtree(package)
    library.unlink()
    assert run('--run-bytecode', relocated / 'indices.obc') == b'int8 ffi ok\n'
    assert run(executable=relocated / 'indices-app') == b'int8 ffi ok\n'

    raylib_header = root / 'build/raylib/raylib.h'
    raylib_library = root / 'examples/games/FactionWars/vendor/raylib/lib/libraylib.so.6.2.0'
    if raylib_header.exists() and raylib_library.exists():
        subprocess.run([sys.executable, str(root / 'tools/bindgen.py'), '--header', str(raylib_header),
                        '--library', str(raylib_library), '--output', str(work / 'raylib'),
                        '--function', 'TextSplit', '--clang-python-path', str(clang_path)], check=True,
                        stdout=subprocess.DEVNULL)
        entry.write_text('''use "raylib/bindings.oby"
run := () {
    count := 0
    parts := TextSplit("one,two,three".to_cstr(), int8(','), count)
    assert(count == 3 and parts != null)
}
run()
''')
        run(entry)
        run('--compile', entry, output / 'textsplit.obc')
        run('--run-bytecode', output / 'textsplit.obc')
        print('pinned raylib TextSplit signed-char delimiter ok')
print('int8 C ABI ok (negative scalars, mixed fields, signed pointers, text storage and relocated artifacts)')

"""Unsigned-short C oracle, generated declarations and relocated consumers."""
from pathlib import Path
import os
import shutil
import subprocess
import sys
import tempfile

root = Path(__file__).resolve().parents[1]
oby = Path(os.environ.get('OBY_TEST_EXECUTABLE', root / 'build/oby')).resolve()
clang_path = Path(os.environ.get('OBY_LIBCLANG_PYTHON_PATH', root / 'build/native-tools'))
with tempfile.TemporaryDirectory(prefix='uint16-ffi-', dir=root / 'build') as temporary:
    work = Path(temporary)
    header = work / 'fixture.h'
    header.write_text('''#include <stdbool.h>
typedef unsigned short MeshIndex;
typedef struct { unsigned char tag; MeshIndex index; bool enabled; double weight; } IndexRecord;
MeshIndex echo_index(MeshIndex value);
MeshIndex many_indices(MeshIndex a, MeshIndex b, MeshIndex c, MeshIndex d, MeshIndex e, MeshIndex f, MeshIndex g, MeshIndex h, MeshIndex i);
IndexRecord change_record(IndexRecord record, MeshIndex index);
void update_indices(MeshIndex *indices, int count);
MeshIndex read_index(MeshIndex *indices, int index);
int index_alignment(MeshIndex *index);
''')
    source = work / 'fixture.c'
    source.write_text('''#include "fixture.h"
#include <stddef.h>
#include <stdint.h>
_Static_assert(sizeof(MeshIndex) == 2 && _Alignof(MeshIndex) == 2, "target unsigned-short ABI");
_Static_assert(offsetof(IndexRecord, index) == 2 && offsetof(IndexRecord, enabled) == 4 &&
               offsetof(IndexRecord, weight) == 8 && sizeof(IndexRecord) == 16, "mixed layout");
MeshIndex echo_index(MeshIndex value) { return value; }
MeshIndex many_indices(MeshIndex a, MeshIndex b, MeshIndex c, MeshIndex d, MeshIndex e, MeshIndex f, MeshIndex g, MeshIndex h, MeshIndex i) {
    return (MeshIndex)(a + b + c + d + e + f + g + h + i);
}
IndexRecord change_record(IndexRecord record, MeshIndex index) { record.index = index; return record; }
void update_indices(MeshIndex *indices, int count) { for (int i = 0; i < count; i++) indices[i] += 1; }
MeshIndex read_index(MeshIndex *indices, int index) { return indices[index]; }
int index_alignment(MeshIndex *index) { return (int)((uintptr_t)index % _Alignof(MeshIndex)); }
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
    assert 'echo_index(uint16 value) -> uint16' in bindings
    assert 'uint16 index' in bindings and 'ref<uint16> indices' in bindings
    entry = work / 'main.oby'
    entry.write_text('''use "package/bindings.oby"
run := () {
    byte prefix = 173
    uint16 value = 65535
    byte suffix = 219
    assert(echo_index(value) == 65535 and echo_index(32768) == 32768)
    assert(many_indices(65535,1,2,3,4,5,6,7,8) == 35)
    assert(index_alignment(value) == 0)
    assert(read_index(value, 0) == 65535)
    update_indices(value, 1)
    assert(value == 0 and prefix == 173 and suffix == 219)
    IndexRecord before = [173, 65535, true, 2.5]
    after := change_record(before, 32768)
    assert(after.index == 32768 and after.tag == 173 and after.enabled and after.weight == 2.5)
    assert(before.index == 65535)
    uint16[] indices = [0, 32768, 65535]
    update_indices(indices[0], indices.length)
    assert(indices[0] == 1 and indices[1] == 32769 and indices[2] == 0)
    assert(read_index(indices[0], 1) == 32769)
}
run()
print("uint16 ffi ok\\n")
''')
    run('-check', entry)
    assert run(entry) == b'uint16 ffi ok\n'
    emitted = work / 'emitted.oby'
    emitted.write_bytes(run('-emit', entry))
    assert run(emitted) == b'uint16 ffi ok\n'
    output = work / 'output'
    output.mkdir()
    run('--compile', entry, output / 'indices.obc')
    run('--bundle', entry, output / 'indices-app')
    relocated = work / 'relocated'
    shutil.copytree(output, relocated)
    shutil.rmtree(package)
    library.unlink()
    assert run('--run-bytecode', relocated / 'indices.obc') == b'uint16 ffi ok\n'
    assert run(executable=relocated / 'indices-app') == b'uint16 ffi ok\n'

    raylib_header = root / 'build/raylib/raylib.h'
    if raylib_header.exists():
        mesh_header = work / 'mesh.h'
        mesh_header.write_text(f'#include "{raylib_header}"\nMesh probe_mesh(unsigned short *indices, int count);\nunsigned short probe_index(Mesh mesh, int index);\n')
        mesh_source = work / 'mesh.c'
        mesh_source.write_text('''#include "mesh.h"
Mesh probe_mesh(unsigned short *indices, int count) { Mesh mesh = {0}; mesh.indices = indices; mesh.vertexCount = count; return mesh; }
unsigned short probe_index(Mesh mesh, int index) { return mesh.indices[index]; }
''')
        mesh_library = work / 'libmeshprobe.so'
        subprocess.run(['gcc', '-std=c17', '-O2', '-fPIC', '-shared', str(mesh_source), '-o', str(mesh_library)], check=True)
        generate(mesh_header, mesh_library, work / 'mesh')
        entry.write_text('''use "mesh/bindings.oby"
run := () { uint16[] indices = [0, 32768, 65535]; mesh := probe_mesh(indices[0], indices.length)
    assert(mesh.vertexCount == 3 and probe_index(mesh, 0) == 0)
    assert(probe_index(mesh, 1) == 32768 and probe_index(mesh, 2) == 65535)
}
run()
''')
        run(entry)
        run('--compile', entry, output / 'mesh.obc')
        run('--run-bytecode', output / 'mesh.obc')
        print('pinned raylib Mesh.indices C layout and by-value calls ok')
    else:
        print('pinned raylib Mesh probe not run: cached header unavailable')
print('uint16 C ABI ok (scalars, mixed fields, pointers, alignment, overflow arguments and relocated artifacts)')

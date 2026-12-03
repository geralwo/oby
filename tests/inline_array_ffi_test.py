"""Inline C arrays keep their storage, nested layouts and aggregate calling ABI."""
from pathlib import Path
import os
import shutil
import subprocess
import sys
import tempfile

root = Path(__file__).resolve().parents[1]
oby = Path(os.environ.get('OBY_TEST_EXECUTABLE', root / 'build/oby')).resolve()
clang_path = Path(os.environ.get('OBY_LIBCLANG_PYTHON_PATH', root / 'build/native-tools'))
with tempfile.TemporaryDirectory(prefix='inline-arrays-', dir=root / 'build') as temporary:
    work = Path(temporary)
    header = work / 'fixture.h'
    header.write_text('''#include <stdbool.h>
typedef struct { float x; float y; float z; } ArrayProbeVector;
typedef ArrayProbeVector ArrayProbeAlias;
typedef struct { float values[4]; } ArrayProbeFloat4;
typedef struct { unsigned char tag; float coefficients[4]; unsigned short indices[3]; bool flags[5]; char name[8]; ArrayProbeVector vectors[2]; float grid[2][3]; } ArrayProbeRecord;
ArrayProbeRecord make_record(void);
ArrayProbeRecord change_record(ArrayProbeRecord record);
ArrayProbeAlias echo_vector(ArrayProbeAlias value);
ArrayProbeFloat4 make_four(void);
ArrayProbeFloat4 change_four(ArrayProbeFloat4 value);
void change_pointer(ArrayProbeRecord *record);
''')
    source = work / 'fixture.c'
    source.write_text('''#include "fixture.h"
#include <string.h>
ArrayProbeRecord make_record(void) {
    ArrayProbeRecord r = {0}; r.tag = 219; r.coefficients[2] = 2.5f;
    r.indices[2] = 65535; r.flags[4] = true; r.name[6] = (char)255; r.name[7] = 'Z';
    r.vectors[1].y = 5; r.grid[1][2] = 42; return r;
}
ArrayProbeRecord change_record(ArrayProbeRecord r) {
    r.coefficients[2] += 1; r.indices[1] = 32768; r.flags[0] = true;
    r.name[0] = 'A'; r.vectors[0].z = 17; r.grid[0][1] = 7; return r;
}
ArrayProbeAlias echo_vector(ArrayProbeAlias value) { return value; }
ArrayProbeFloat4 make_four(void) { ArrayProbeFloat4 r = {{1,2,3,4}}; return r; }
ArrayProbeFloat4 change_four(ArrayProbeFloat4 r) { r.values[1] += r.values[2]; return r; }
void change_pointer(ArrayProbeRecord *r) { r->indices[0] = 65535; r->grid[1][1] = 11; }
''')
    library = work / 'libarrays.so'
    subprocess.run(['gcc', '-std=c17', '-O2', '-fPIC', '-shared', str(source), '-o', str(library)], check=True)

    def generate(header, library, output, namespace):
        subprocess.run([sys.executable, str(root / 'tools/bindgen.py'), '--header', str(header),
                        '--library', str(library), '--output', str(output), '--namespace', namespace,
                        '--clang-python-path', str(clang_path)], check=True, stdout=subprocess.DEVNULL)

    def run(*args, executable=oby):
        result = subprocess.run([str(executable), *map(str, args)], cwd=work,
                                capture_output=True, timeout=60)
        assert result.returncode == 0, (args, result.stdout, result.stderr)
        return result.stdout

    package = work / 'package'
    generate(header, library, package, 'Arrays')
    first = (package / 'bindings.oby').read_bytes()
    generate(header, library, package, 'Arrays')
    assert first == (package / 'bindings.oby').read_bytes()
    assert b'struct byte[8]' in first and b'struct float[4]' in first
    assert b'type ArrayProbeAlias = ArrayProbeVector' in first
    assert first.count(b'ArrayProbeVector := struct') == 1
    assert not list(package.rglob('*.json'))
    entry = work / 'main.oby'
    entry.write_text('''use "package/bindings.oby"
run := () {
    Arrays::ArrayProbeVector vector = [1, 2, 3]
    Arrays::ArrayProbeAlias alias = vector
    echoed := Arrays::echo_vector(alias)
    assert(echoed.x == 1 and echoed.y == 2 and echoed.z == 3)
    original := Arrays::make_record()
    assert(original.tag == 219 and original.coefficients[2] == 2.5)
    assert(original.indices[2] == 65535 and original.flags[4])
    assert(original.name[6] == 255 and original.name[7] == 'Z' and original.vectors[1].y == 5)
    assert(original.grid[1][2] == 42)
    changed := Arrays::change_record(original)
    assert(changed.coefficients[2] == 3.5 and changed.indices[1] == 32768)
    assert(changed.flags[0] and changed.name[0] == 'A')
    assert(changed.vectors[0].z == 17 and changed.grid[0][1] == 7)
    assert(original.coefficients[2] == 2.5 and original.indices[1] == 0)
    changed.grid[0][2] = 29
    assert(changed.grid[0][2] == 29)
    Arrays::change_pointer(changed)
    assert(changed.indices[0] == 65535 and changed.grid[1][1] == 11)
    small := Arrays::make_four()
    assert(small.values[0] == 1 and small.values[3] == 4)
    updated := Arrays::change_four(small)
    assert(updated.values[1] == 5 and small.values[1] == 2)
}
run()
print("inline arrays ok\\n")
''')
    run('-check', entry)
    assert run(entry) == b'inline arrays ok\n'
    for bad_declaration, reason in [
        ('typedef struct { void *items[2]; } Bad; Bad bad(Bad value);', 'arrays of pointers'),
        ('typedef struct { int count; float items[]; } Bad; Bad bad(Bad value);', 'unsupported C type'),
        ('typedef struct { float items[16385]; } Bad; Bad bad(Bad value);', 'storage budget'),
    ]:
        invalid = work / 'invalid.h'
        invalid.write_text(bad_declaration)
        bad_output = work / 'bad_output'
        rejected = subprocess.run([sys.executable, str(root / 'tools/bindgen.py'), '--header', str(invalid),
            '--library', str(library), '--output', str(bad_output), '--clang-python-path', str(clang_path)],
            capture_output=True, timeout=30)
        assert rejected.returncode and reason.encode() in rejected.stderr, rejected.stderr
        assert not (bad_output / 'bindings.oby').exists()
    emitted = work / 'emitted.oby'
    emitted.write_bytes(run('-emit', entry))
    assert run(emitted) == b'inline arrays ok\n'
    output = work / 'output'
    output.mkdir()
    run('--compile', entry, output / 'arrays.obc')
    run('--bundle', entry, output / 'arrays-app')
    relocated = work / 'relocated'
    shutil.copytree(output, relocated)
    shutil.rmtree(package)
    library.unlink()
    assert run('--run-bytecode', relocated / 'arrays.obc') == b'inline arrays ok\n'
    assert run(executable=relocated / 'arrays-app') == b'inline arrays ok\n'

    raylib_header = root / 'build/raylib/raylib.h'
    if raylib_header.exists():
        probe_header = work / 'raylib_arrays.h'
        probe_header.write_text(f'#include "{raylib_header}"\nVrDeviceInfo probe_device(void);\nVrStereoConfig probe_stereo(void);\nBoneInfo probe_bone(void);\n')
        probe_source = work / 'raylib_arrays.c'
        probe_source.write_text('''#include "raylib_arrays.h"
VrDeviceInfo probe_device(void) { VrDeviceInfo r = {0}; r.lensDistortionValues[3] = 4; r.chromaAbCorrection[2] = 3; return r; }
VrStereoConfig probe_stereo(void) { VrStereoConfig r = {0}; r.projection[1].m15 = 7; r.viewOffset[1].m14 = 5; return r; }
BoneInfo probe_bone(void) { BoneInfo r = {0}; r.name[0] = 'B'; r.name[31] = 'Z'; r.parent = 42; return r; }
''')
        probe_library = work / 'libraylibarrays.so'
        subprocess.run(['gcc', '-std=c17', '-O2', '-fPIC', '-shared', str(probe_source), '-o', str(probe_library)], check=True)
        generate(probe_header, probe_library, work / 'probe', 'Probe')
        entry.write_text('''use "probe/bindings.oby"
run := () { device := Probe::probe_device(); stereo := Probe::probe_stereo(); bone := Probe::probe_bone()
    assert(device.lensDistortionValues[3] == 4 and device.chromaAbCorrection[2] == 3)
    assert(stereo.projection[1].m15 == 7 and stereo.viewOffset[1].m14 == 5)
    assert(bone.name[0] == 'B' and bone.name[31] == 'Z' and bone.parent == 42)
}
run()
''')
        run(entry)
        print('pinned raylib VR arrays and BoneInfo character storage ok')
    else:
        print('pinned raylib inline-array probe not run: cached header unavailable')
print('inline C arrays ok (nested/record/char/bool storage, SSE aggregate ABI, pointers, determinism and relocated artifacts)')

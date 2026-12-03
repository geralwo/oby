"""Self-contained C imports: source, checking, LSP, raw images and relocation."""
from pathlib import Path
import importlib.util
import json
import os
import shutil
import subprocess
import sys
import tempfile

root = Path(__file__).resolve().parent.parent
oby = Path(os.environ.get('OBY_TEST_EXECUTABLE', root / 'build/oby')).resolve()
checks = 0
with tempfile.TemporaryDirectory(prefix='native-source-', dir=root / 'build') as temporary:
    work = Path(temporary)
    package = work / 'vendor' / 'fixture'
    package.mkdir(parents=True)
    marker = work / 'loaded'
    env = dict(os.environ, OBY_NATIVE_LOAD_MARKER=str(marker))

    def run(*args, ok=True, contains=None, executable=oby, input=None):
        global checks
        result = subprocess.run([str(executable), *map(str, args)], cwd=work,
                                env=env, input=input, capture_output=True, timeout=90)
        assert (result.returncode == 0) == ok, (args, result.returncode, result.stdout, result.stderr)
        if contains:
            assert contains.encode() in result.stdout + result.stderr, (args, result.stdout, result.stderr)
        checks += 1
        return result

    header = package / 'fixture.h'
    header.write_text('''#include <stdbool.h>
typedef struct { int x; double y; } Point;
typedef struct { ''' + ' '.join(f'double f{i};' for i in range(80)) + ''' } Large;
typedef struct { Point point; int tag; } Nested;
Nested nest(Point point, int tag);
int shared_counter(int delta);
Point shift(Point p, int delta);
Large large_value(Large p);
int text_length(const char *text);
const char *borrowed_text(void);
void store(int *pointer, int value);
void rebind(int **pointer, int *value);
bool boolean_result(int value);
''')
    source = package / 'fixture.c'
    source.write_text('''#include "fixture.h"
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
__attribute__((constructor)) static void loaded(void) {
    const char *path = getenv("OBY_NATIVE_LOAD_MARKER");
    if (path) { FILE *file = fopen(path, "a"); if(file) {fputs("loaded\\n", file); fclose(file);} }
}
int shared_counter(int delta) {static int value; value+=delta;return value;}
Nested nest(Point point,int tag) {Nested n={point,tag};return n;}
Point shift(Point p,int delta) {p.x+=delta;return p;}
Large large_value(Large p) {p.f79+=2;return p;}
int text_length(const char *text) {return (int)strlen(text);}
const char *borrowed_text(void) {return "from C";}
void store(int *pointer,int value) {*pointer=value;}
void rebind(int **pointer,int *value) {*pointer=value;}
bool boolean_result(int value) {return value != 0;}
''')
    library = package / 'libfixture.so'
    subprocess.run(['gcc', '-std=c17', '-O2', '-fPIC', '-shared', str(source), '-o', str(library)], check=True)
    declarations = '''Point := struct { int x; double y }
Large := struct double[80]
extern "C" "libfixture.so" {
    shift(Point p, int delta) -> Point
    large_value(Large p) -> Large
    text_length(ref<byte> text) -> int
    borrowed_text() -> ref<byte>
    store(ref<int> pointer, int value)
    rebind(ref<ref<int>> pointer, ref<int> value)
    boolean_result(int value) -> byte
    nonexistent_but_unused()
}
shift_alias := shift
'''
    bindings = package / 'bindings.oby'
    bindings.write_text(declarations)
    entry = work / 'main.oby'
    entry.write_text('''use "vendor/fixture/bindings.oby"
Point p = [4, 2.5]
q := shift_alias(p, 3)
assert(boolean_result(0) == 0 and boolean_result(7) == 1)
assert(q.x == 7 and q.y == 2.5 and p.x == 4)
Large a = [''' + ','.join(['0'] * 79 + ['40']) + ''']
b := large_value(a)
assert(a[79] == 40 and b[79] == 42)
title := "Hello from Oby"
assert(text_length(title.to_cstr()) == 14)
ref<byte> first = title.to_cstr()
ref<byte> second = title.to_cstr()
assert(first == second)
copy := String::from_cstr(first)
assert(copy == title)
assert(text_length("".to_cstr()) == 0)
ref<byte> returned = borrowed_text()
assert(String::from_cstr(returned) == "from C")
int n = 1
int other = 2
ref<int> pointer = ref n
rebind(ref pointer, ref other)
store(pointer, 42)
assert(n == 1 and other == 42)
print("source bindings ok\\n")
''')
    hidden = library.with_suffix('.hidden')
    library.rename(hidden)
    for mode in ['-check', '-emit', '-disasm', '-printast-all']:
        run(mode, entry)
    run(entry, ok=False, contains='cannot load C library')
    assert not marker.exists(), 'checking loaded C code'
    library = hidden.rename(library)
    emitted = run('-emit', bindings).stdout
    roundtrip = package / 'roundtrip.oby'
    roundtrip.write_bytes(emitted)
    run('-check', roundtrip)
    run(entry, contains='source bindings ok')
    marker.unlink()
    namespaced = package / 'namespaced.oby'
    namespace_source = '\n'.join(f"""{name} := extern "C" "libfixture.so" {{
    Point := struct {{ int x; double y }}
    Nested := struct {{ Point point; int tag }}
    type Count = int
    shift(Point point, Count delta) -> Point
    nest(Point point, int tag) -> Nested
    shared_counter(int delta) -> int
    boolean_result(int value) -> byte
}}
""" for name in ['First', 'Second'])
    namespaced.write_text(namespace_source)
    namespace_entry = work / 'namespace.oby'
    namespace_program = """use "vendor/fixture/namespaced.oby"
First::Point a = [1,2.5]
Second::Point b = [4,5.5]
x := First::shift(a, 41)
y := Second::shift(b, 38)
nested := First::nest(a, 42)
assert(x.x == 42 and y.x == 42 and x.y == 2.5 and y.y == 5.5)
assert(nested.point.x == 1 and nested.tag == 42)
assert(First::boolean_result(0) == 0 and Second::boolean_result(9) == 1)
assert(First::shared_counter(1) == 1 and Second::shared_counter(1) == 2)
First::renamed := First::shift
z := First::renamed(a, 41)
assert(z.x == 42)
print("namespaces ok\\n")
"""
    namespace_entry.write_text(namespace_program)
    library.rename(hidden)
    run('-check', namespace_entry)
    run('-disasm', namespace_entry)
    assert not marker.exists()
    hidden.rename(library)
    run(namespace_entry, contains='namespaces ok')
    namespaced.write_bytes(run('-emit', namespaced).stdout)
    run(namespace_entry, contains='namespaces ok')
    bad_namespace = work / 'bad_namespace.oby'
    for code, error in [
        ('Point p = [1,2.5]', 'unknown'),
        ('shift(1,2)', 'unknown'),
        ('First value = {}', 'not a value type'),
        ('First.shift([1,2.5],1)', "use '::'"),
        ('First::Point p = [1,2.5]\nSecond::shift(p,1)', "expects 'Second::Point'"),
    ]:
        bad_namespace.write_text('use "vendor/fixture/namespaced.oby"\n'+code+'\n')
        run('-check', bad_namespace, ok=False, contains=error)
    marker.unlink(missing_ok=True)
    out = work / 'out'
    out.mkdir()
    run('--compile', entry, out / 'app.obc')
    run('--bundle', entry, out / 'app')
    run('--compile', namespace_entry, out / 'namespace.obc')
    run('--bundle', namespace_entry, out / 'namespace-app')
    assert not marker.exists(), 'compilation loaded C code'
    assert not list(out.rglob('*.json')), 'deployment emitted JSON sidecars'
    # Replacing the binary does not require editing a package ID/version.
    library.write_bytes(library.read_bytes() + b'oby deployment revision 2')
    run('--compile', entry, out / 'revision.obc')
    assert len(list(out.rglob('libfixture.so'))) == 3
    run('--run-bytecode', out / 'revision.obc', contains='source bindings ok')
    relocated = work / 'relocated'
    shutil.copytree(out, relocated)
    shutil.rmtree(work / 'vendor')
    run('--run-bytecode', relocated / 'app.obc', contains='source bindings ok')
    run(executable=relocated / 'app', contains='source bindings ok')
    run('--run-bytecode', relocated / 'namespace.obc', contains='namespaces ok')
    run(executable=relocated / 'namespace-app', contains='namespaces ok')

    case = work / 'case.oby'
    for text, error in [
        ('text := "a\\0b"\ntext.to_cstr()\n', 'embedded NUL'),
        ('String text = null\ntext.to_cstr()\n', 'non-null String'),
        ('String::from_cstr(null)\n', 'non-null C string'),
    ]:
        case.write_text(text)
        run(case, ok=False, contains=error)
    for text, error in [
        ('extern "Rust" "lib.so" { f() }', 'C calling convention'),
        ('extern "C" "lib.so" { f(String text) }', 'to_cstr'),
        ('extern "C" "lib.so" { f() -> String }', 'to_cstr'),
        ('extern "C" "../lib.so" { f() }', 'components'),
        ('extern "C" "lib.so" { f(int[] values) }', 'C-compatible'),
        ('extern "C" "lib.so" { f() {} }', 'separator'),
        ('run := () { extern "C" "lib.so" { f() } }', 'top level'),
        ('extern "C" "lib.so" { f(); f() }', 'duplicate'),
    ]:
        case.write_text(text + '\n')
        run('-check', case, ok=False, contains=error)

    # LSP checks source declarations without the library, including an edited import.
    package.mkdir(parents=True)
    bindings.write_text(declarations)
    marker.unlink(missing_ok=True)

    def frame(method, params=None, id=None):
        body = {'jsonrpc': '2.0', 'method': method}
        if params is not None: body['params'] = params
        if id is not None: body['id'] = id
        data = json.dumps(body).encode()
        return f'Content-Length: {len(data)}\r\n\r\n'.encode() + data

    request = (frame('initialize', {}, 1) + frame('textDocument/didOpen', {
        'textDocument': {'uri': entry.as_uri(), 'languageId': 'oby', 'version': 1, 'text': entry.read_text()}
    }) + frame('shutdown', {}, 2) + frame('exit'))
    reply = run('--lsp', input=request)
    messages = [json.loads(p.split(b'\r\n\r\n', 1)[1]) for p in reply.stdout.split(b'Content-Length: ')[1:]]
    diagnostics = [m['params']['diagnostics'] for m in messages if m.get('method') == 'textDocument/publishDiagnostics']
    assert diagnostics and not any(diagnostics), diagnostics
    assert not marker.exists()
    edited = declarations.replace('text_length(ref<byte> text)', 'text_length(ref<double> text)')
    request = (frame('initialize', {}, 1) + frame('textDocument/didOpen', {
        'textDocument': {'uri': entry.as_uri(), 'languageId': 'oby', 'version': 1, 'text': entry.read_text()}
    }) + frame('textDocument/didOpen', {
        'textDocument': {'uri': bindings.as_uri(), 'languageId': 'oby', 'version': 1, 'text': edited}
    }) + frame('shutdown', {}, 2) + frame('exit'))
    reply = run('--lsp', input=request)
    messages = [json.loads(p.split(b'\r\n\r\n', 1)[1]) for p in reply.stdout.split(b'Content-Length: ')[1:]]
    diagnostics = [m['params']['diagnostics'] for m in messages
                   if m.get('method') == 'textDocument/publishDiagnostics'
                   and m['params']['uri'] == entry.as_uri()]
    assert diagnostics and any(diagnostics), diagnostics
    assert not marker.exists()

    # Namespace members are available to LSP queries without loading C code.
    namespaced.write_text(namespace_source)
    namespace_lines = namespace_program.splitlines()
    line = next(i for i, text in enumerate(namespace_lines) if 'First::shift' in text)
    column = namespace_lines[line].index('First::shift') + len('First::')
    request = (frame('initialize', {}, 1) + frame('textDocument/didOpen', {
        'textDocument': {'uri': namespace_entry.as_uri(), 'languageId': 'oby', 'version': 1, 'text': namespace_program}
    }) + frame('textDocument/completion', {'textDocument': {'uri': namespace_entry.as_uri()},
        'position': {'line': line, 'character': column}}, 3)
       + frame('textDocument/hover', {'textDocument': {'uri': namespace_entry.as_uri()},
        'position': {'line': line, 'character': column+1}}, 4)
       + frame('shutdown', {}, 5) + frame('exit'))
    reply = run('--lsp', input=request)
    messages = [json.loads(p.split(b'\r\n\r\n', 1)[1]) for p in reply.stdout.split(b'Content-Length: ')[1:]]
    result = next(m['result'] for m in messages if m.get('id') == 3)
    items = result.get('items', []) if isinstance(result, dict) else result
    assert {'Point', 'Nested', 'shift', 'nest'} <= {item['label'] for item in items}, items
    hover = next(m['result'] for m in messages if m.get('id') == 4)
    assert 'First::Point' in json.dumps(hover), hover
    assert not marker.exists()

    # Header generation defaults to source-only declarations and a library.
    clang_path = Path(os.environ.get('OBY_LIBCLANG_PYTHON_PATH', root / 'build/native-tools'))
    sys.path.insert(0, str(clang_path))
    if importlib.util.find_spec('clang') is not None:
        # Restore the author's inputs; consumers above ran without them.
        header.write_text('#include <stdbool.h>\ntypedef struct { int x; double y; } Point;\nPoint shift(Point p,int delta);\nbool boolean_result(int value);\n')
        generated = work / 'generated'
        deployed_library = next(relocated.rglob('libfixture.so'))
        author_library = work / 'libcafé$fixture.so'
        shutil.copy2(deployed_library, author_library)
        subprocess.run([sys.executable, str(root / 'tools/bindgen.py'), '--header', str(header),
                        '--library', str(author_library), '--output', str(generated),
                        '--clang-python-path', str(clang_path)], check=True, stdout=subprocess.DEVNULL)
        assert not list(generated.rglob('*.json'))
        assert 'extern "C"' in (generated / 'bindings.oby').read_text()
        case.write_text('use "generated/bindings.oby"\nPoint p = [1,2.5]\nq := shift(p,41)\nassert(q.x == 42)\nassert(boolean_result(0) == 0 and boolean_result(7) == 1)\n')
        run(case)
        generated_namespace = work / 'generated_namespace'
        run(root / 'tools/bindgen.py', '--header', header, '--library', author_library,
            '--output', generated_namespace, '--clang-python-path', clang_path,
            '--namespace', 'Generated', '--native-prefix', 'c_', executable=sys.executable)
        case.write_text('use "generated_namespace/bindings.oby"\nGenerated::Point p = [1,2.5]\nq := Generated::c_shift(p,41)\nassert(q.x == 42)\nassert(Generated::boolean_result(3) == 1)\n')
        run(case)
        header.write_text('#include <stdbool.h>\nvoid unsupported_input(bool value);\n')
        run(root / 'tools/bindgen.py', '--header', header, '--library', author_library,
            '--output', work / 'rejected', '--clang-python-path', clang_path,
            executable=sys.executable, ok=False, contains='unsupported C type')
        assert not (work / 'rejected' / 'bindings.oby').exists()
    else:
        print('source header generator check skipped: install libclang')
print(f'source native bindings ok ({checks} checks)')

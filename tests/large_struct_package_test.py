"""Large inline values and ordinary C structs, including reference-only large layouts."""
from pathlib import Path
import os,subprocess,tempfile,json,sys,importlib.util,shutil
root=Path(__file__).resolve().parent.parent
oby=Path(os.environ.get('OBY_TEST_EXECUTABLE',root/'build/oby')).resolve()
checks=0
with tempfile.TemporaryDirectory(prefix='large-struct-',dir=root/'build') as temporary:
    work=Path(temporary)
    def run(args,ok=True,message=None):
        global checks
        r=subprocess.run(list(map(str,args)),cwd=root,capture_output=True,timeout=90)
        assert (r.returncode==0)==ok,(args,r.stdout,r.stderr)
        if message:assert message.encode() in r.stdout+r.stderr,(args,r.stderr)
        checks+=1;return r
    entry=root/'tests/large_struct_test.oby'
    run([oby,entry],message='large structs ok')
    listing=run([oby,'-disasm',entry]).stdout
    assert b'MOVEN_WIDE' in listing and (b'LOADREF_WIDE' in listing or b'PTROFFSET_WIDE' in listing)
    run([oby,'--compile',entry,work/'app.obc']);run([oby,'--run-bytecode',work/'app.obc'])
    run([oby,'--bundle',entry,work/'app']);run([work/'app'])
    bad=work/'frame.oby';bad.write_text('Huge := struct byte[70000]\nf := (Huge value) {}\n')
    run([oby,'-check',bad]);run([oby,'-disasm',bad],False,'65536')
    # Exact old-limit boundaries and natural padding into a 256-byte layout.
    lines=[]
    for size in [255,256,257,512]:
        lines += [f'B{size} := struct byte[{size}]',f'B{size} a{size} = ['+', '.join(['0']*(size-1)+['42'])+']',f'b{size} := a{size}',f'assert(b{size}[{size-1}] == 42 and b{size} == a{size})']
    lines+=['Doubles := struct double[31]','Padded := struct { Doubles data; byte tail }','Doubles data = ['+', '.join(['0']*31)+']','Padded p = [data, 7]','q := p','assert(q == p and q.tail == 7)']
    boundary=work/'boundaries.oby';boundary.write_text('\n'.join(lines)+'\n');run([oby,boundary])
    # Global offsets are independent of the 16-bit register address range.
    globals_case=work/'globals.oby'
    declarations=['Chunk := struct byte[1024]', 'make_chunk := () -> Chunk { return ['+', '.join(['0']*1023+['42'])+'] }']
    declarations += [f'Chunk g{i} = make_chunk()' for i in range(70)]
    declarations += ['String title = "before"','title = "after"','assert(title == "after" and g69[1023] == 42)']
    globals_case.write_text('\n'.join(declarations)+'\n')
    run([oby,globals_case]);run([oby,'--compile',globals_case,work/'globals.obc']);run([oby,'--run-bytecode',work/'globals.obc'])
    clang_path=Path(os.environ.get('OBY_LIBCLANG_PYTHON_PATH',root/'build/native-tools'))
    sys.path.insert(0,str(clang_path))
    if importlib.util.find_spec('clang') is None:
        print('large C binding checks skipped: install libclang');print(f'large structs ok ({checks} checks)');sys.exit(0)
    header=work/'large.h'
    header.write_text('#include <stdint.h>\n'+'typedef struct {\n'+''.join(f'double f{i};\n' for i in range(600))+'unsigned char tail;\n} Large;\n'+
        'typedef struct {\n'+''.join(f'double f{i};\n' for i in range(9000))+'int tail;\n} Huge;\n'+
        'Large large_make(void);\nLarge large_shift(Large value, double delta);\nHuge *huge_view(void);\n')
    source=work/'large.c';source.write_text('#include "large.h"\n#include <stddef.h>\n#include <string.h>\n'+
        'Large large_make(void) {Large v={0};v.f0=1;v.f300=2;v.f599=3;v.tail=42;return v;}\n'+
        'Large large_shift(Large v,double delta) {v.f599+=delta;memset((unsigned char*)&v+offsetof(Large,tail)+1,0xa5,sizeof(v)-offsetof(Large,tail)-1);return v;}\n'+
        'Huge *huge_view(void) {static Huge h;h.f8999=3.5;h.tail=42;return &h;}\n')
    library=work/'liblarge.so';run(['gcc','-std=c17','-O2','-fPIC','-shared',source,'-o',library])
    package=work/'package'
    run(['python3',root/'tools/bindgen.py','--legacy-manifest','--header',header,'--library',library,'--output',package,'--id','large','--version','1.0.0','--clang-python-path',clang_path])
    (work/'oby.project.json').write_text(json.dumps({'schema':1,'native_packages':['package/package.json']}))
    app=work/'native.oby';app.write_text("""use "package/bindings.oby"
a := large_make()
b := large_shift(a, 1.25)
assert(a.f0 == 1 and a.f300 == 2 and a.f599 == 3 and a.tail == 42)
assert(b.f599 == 4.25 and b.tail == 42)
c := large_shift(a, 0.0)
assert(a == c)
ref<Huge> view = huge_view()
assert(view.tail == 42 and view.f8999 == 3.5)
view.tail = 99
assert(view.tail == 99)
print("large C structs ok\\n")
""")
    lib=package/'lib/liblarge.so';hidden=package/'lib/hidden.so';lib.rename(hidden)
    run([oby,'-check',app]);hidden.rename(lib)
    run([oby,app],message='large C structs ok')
    out=work/'out';out.mkdir();run([oby,'--compile',app,out/'native.obc']);run([oby,'--run-bytecode',out/'native.obc'])
    run([oby,'--bundle',app,out/'app-native']);relocated=work/'relocated';shutil.copytree(out,relocated);run([relocated/'app-native'])
    metadata=package/'package.json';original=metadata.read_text();data=json.loads(original)
    data['types']['Large']['fields'][-1]['offset']-=1;metadata.write_text(json.dumps(data))
    run([oby,'-check',app],False,'libffi');metadata.write_text(original)
print(f'large structs ok ({checks} checks)')




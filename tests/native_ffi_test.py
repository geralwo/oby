"""Consumer tests require no header parser, generated adapter or C compiler at runtime."""
from pathlib import Path
import copy, json, os, shutil, subprocess, tempfile
root=Path(__file__).resolve().parent.parent
oby=Path(os.environ.get('OBY_TEST_EXECUTABLE',root/'build/oby')).resolve()
checks=0
with tempfile.TemporaryDirectory(prefix='native-ffi-',dir=root/'build') as scratch:
    work=Path(scratch);package=work/'package'
    subprocess.run(['python3',str(root/'tools/build_ffi_fixture.py'),str(package)],check=True,stdout=subprocess.DEVNULL)
    marker=work/'loaded';env=dict(os.environ,OBY_NATIVE_LOAD_MARKER=str(marker))
    entry=package/'example.oby'; manifest=package/'package.json';original=manifest.read_bytes()
    def run(*args,ok=True,contains=None,input=None,executable=oby):
        global checks
        r=subprocess.run([str(executable),*map(str,args)],cwd=work,env=env,input=input,capture_output=True,timeout=40)
        assert (r.returncode==0)==ok,(args,r.returncode,r.stdout,r.stderr)
        if contains:assert contains.encode() in r.stdout+r.stderr,(args,r.stdout,r.stderr)
        checks+=1;return r
    def script(text):
        p=package/'case.oby';p.write_text('use "bindings.oby"\n'+text+'\n');return p
    library=package/'lib/libfixture.so';hidden=package/'lib/hidden.so'
    library.rename(hidden)
    for mode in ['-check','-emit','-disasm']:run(mode,entry)
    run(entry,ok=False,contains='cannot load C library')
    assert not marker.exists()
    hidden.rename(library)
    out=work/'output';out.mkdir()
    run('--compile',entry,out/'app.obc');run('--bundle',entry,out/'app')
    assert not marker.exists(),'compilation opened upstream library'
    run(entry)
    assert marker.read_text()=='loaded\n';marker.unlink()
    relocated=work/'relocated';shutil.copytree(out,relocated)
    assert sorted(p.name for p in (relocated/'native/fixture-ffi/1.0.0/lib').iterdir())==['libfixture.so']
    run('--run-bytecode',relocated/'app.obc');run(executable=relocated/'app')
    dependencies=subprocess.check_output(['ldd',str(relocated/'app')],text=True)
    assert 'libffi.so' not in dependencies,dependencies
    run(script('fixture_null_string()'),ok=False,contains='null C string result')
    run(script('make_label(null, "a\\0b", 1)'),ok=False,contains='embedded NUL')
    run(script('invert_bytes("abc".buffer)'),ok=False,contains='read-only')
    run(script('assert(sum_bytes("abc".buffer) == 294)'))
    marker.unlink(missing_ok=True)
    plain=package/'plain.oby';plain.write_text('number := 42\n');run(plain)
    assert not marker.exists(),'unused libffi package was loaded'
    data=json.loads(original)
    for change in ['offset','size','type','variadic','convention','hash','release']:
        broken=copy.deepcopy(data)
        if change=='offset':broken['types']['FixturePoint']['fields'][1]['offset']=4
        elif change=='size':broken['types']['FixturePoint']['size']=24
        elif change=='type':broken['exports'][0]['result']='UnknownType'
        elif change=='variadic':broken['exports'][0]['variadic']=True
        elif change=='convention':broken['exports'][0]['calling_convention']='stdcall'
        elif change=='hash':broken['exports'][0]['abi_hash']='0000000000000001'
        elif change=='release':
            e=next(e for e in broken['exports'] if e['name']=='fixture_label');e['release']['context']=1
        manifest.write_text(json.dumps(broken));run('-check',entry,ok=False,contains='unsupported libffi')
    manifest.write_bytes(original)
    broken=copy.deepcopy(data);broken['exports'][0]['symbol']='missing_fixture_symbol';manifest.write_text(json.dumps(broken))
    run('-check',entry);run(entry,ok=False,contains='missing C symbol')
    manifest.write_bytes(original)
    # Same-named source structs with changed layout fail semantic ABI checking.
    bindings=package/'bindings.oby';source=bindings.read_text()
    bindings.write_text(source.replace('    double weight','    int weight'))
    run('-check',entry,ok=False,contains='ABI');bindings.write_text(source)
    library.rename(hidden);marker.unlink(missing_ok=True)
    def frame(method,params=None,id=None):
        msg={'jsonrpc':'2.0','method':method}
        if params is not None:msg['params']=params
        if id is not None:msg['id']=id
        body=json.dumps(msg).encode();return f'Content-Length: {len(body)}\r\n\r\n'.encode()+body
    request=(frame('initialize',{},1)+frame('textDocument/didOpen',{'textDocument':{'uri':entry.as_uri(),'languageId':'oby','version':1,'text':entry.read_text()}})+frame('shutdown',{},2)+frame('exit'))
    reply=run('--lsp',input=request)
    messages=[json.loads(p.split(b'\r\n\r\n',1)[1]) for p in reply.stdout.split(b'Content-Length: ')[1:]]
    diagnostics=[m['params']['diagnostics'] for m in messages if m.get('method')=='textDocument/publishDiagnostics']
    assert diagnostics and not any(diagnostics),diagnostics
    assert not marker.exists();hidden.rename(library)
    # Author-only generation: emitted output is reproducible and never loads C code.
    clang_path=Path(os.environ.get('OBY_LIBCLANG_PYTHON_PATH',root/'build/native-tools'))
    try:
        import importlib.util,sys
        sys.path.insert(0,str(clang_path));available=importlib.util.find_spec('clang') is not None
    except ImportError:available=False
    if available:
        command=['python3',str(root/'tools/bindgen.py'),'--legacy-manifest','--header',str(root/'tests/fixtures/native_sdk/fixture.h'),'--library',str(library),'--output',str(work/'generated'),'--id','fixture-ffi','--version','1.0.0','--prefix','fixture_','--hints',str(root/'tests/fixtures/native_ffi/hints.json'),'--clang-python-path',str(clang_path)]
        subprocess.run(command,cwd=work,env=env,check=True,stdout=subprocess.DEVNULL)
        assert (work/'generated/package.json').read_bytes()==original
        assert (work/'generated/bindings.oby').read_text()==source
        assert not marker.exists(),'header generation loaded C code'
        subprocess.run(command,cwd=work,env=env,check=True,stdout=subprocess.DEVNULL)
        assert (work/'generated/package.json').read_bytes()==original
        for declaration,message in [('union U {int a; double b;}; union U fixture_bad(union U a);','unions'),('int fixture_bad(int a, ...);','variadic'),('void fixture_bad(void (*callback)(int));','callbacks'),('struct S {int a:3;}; struct S fixture_bad(struct S a);','bitfields'),('short fixture_bad(short a);','unsupported C type'),('typedef int Aligned __attribute__((aligned(16))); Aligned fixture_bad(Aligned a);','aligned typedefs'),('#pragma pack(push,1)\nstruct S {unsigned char tag; int value;};\n#pragma pack(pop)\nstruct S fixture_bad(struct S a);','non-natural'),('static inline int fixture_bad(int a) {return a;}','inline/static')]:
            header=work/'bad.h';header.write_text(declaration+'\n')
            bad=command.copy();bad[bad.index('--header')+1]=str(header);bad[bad.index('--output')+1]=str(work/'rejected');bad=bad[:bad.index('--hints')]+bad[bad.index('--hints')+2:]
            r=subprocess.run(bad,capture_output=True,text=True)
            assert r.returncode and message in r.stderr,(declaration,r.stderr)
            assert not (work/'rejected/package.json').exists()
            checks+=1
        checks+=2
    else:print('header generator checks skipped (install libclang or set OBY_LIBCLANG_PYTHON_PATH)')
print(f'libffi package ok ({checks} checks)')

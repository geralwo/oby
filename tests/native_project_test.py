"""End-to-end manifest/loader tests. No installed package or header parser required."""
from pathlib import Path
import json, os, shutil, subprocess, tempfile
root = Path(__file__).resolve().parent.parent
oby = Path(os.environ.get('OBY_TEST_EXECUTABLE', root / 'build/oby')).resolve()
checks = 0
with tempfile.TemporaryDirectory(prefix='native-project-', dir=root/'build') as scratch:
    work = Path(scratch)
    package = work/'package'
    subprocess.run(['python3', str(root/'tools/build_native_fixture.py'), str(package)], check=True, stdout=subprocess.DEVNULL)
    marker = work/'loaded'
    env = dict(os.environ, OBY_NATIVE_LOAD_MARKER=str(marker))
    entry = package/'example.oby'
    project = package/'oby.project.json'
    manifest = package/'package.json'
    original = manifest.read_bytes()
    def run(*args, ok=True, contains=None, executable=oby, input=None):
        global checks
        result = subprocess.run([str(executable), *map(str,args)], cwd=work, env=env, input=input, capture_output=True, timeout=40)
        assert (result.returncode == 0) == ok, (args,result.returncode,result.stdout,result.stderr)
        if contains: assert contains.encode() in result.stdout+result.stderr, (args,result.stdout,result.stderr)
        checks += 1
        return result
    def mutate(**fields):
        data=json.loads(original); data.update(fields); manifest.write_text(json.dumps(data))
    for mode in ['-check','-emit','-disasm']:
        run(mode,entry)
    assert not marker.exists(), 'tooling loaded native code'
    run('--project',project,'-check',entry)
    run('--project',ok=False,contains='project')
    run('--project',work/'missing.json','-check',entry,ok=False,contains='cannot read')
    run(entry)
    assert marker.read_text() == 'loaded\n'
    marker.unlink()
    upstream=package/'lib/libfixture.so'; missing=package/'lib/missing.so'
    upstream.rename(missing)
    run('-check',entry)
    run(entry,ok=False,contains='libfixture.so')
    missing.rename(upstream)
    # No adapter needed for typechecking or LSP, and compilation never dlopens.
    adapter=package/'lib/adapter.so'; hidden=package/'lib/hidden.so'
    adapter.rename(hidden)
    run('-check',entry)
    run(entry,ok=False,contains='adapter.so')
    hidden.rename(adapter)
    out=work/'output'; out.mkdir()
    run('--compile',entry,out/'app.obc')
    run('--bundle',entry,out/'app')
    assert not marker.exists(), 'compilation loaded native code'
    # Artifact relocation: only executable/image and native directory are copied.
    relocated=work/'relocated'; shutil.copytree(out,relocated)
    run('--run-bytecode',relocated/'app.obc')
    run(executable=relocated/'app')
    run(relocated/'app.obc',executable=root/'build/oby-run')
    run('--project',project,'--run-bytecode',relocated/'app.obc')
    deployed=relocated/'native/fixture/1.0.0/package.json'
    assert deployed.exists()
    deployed.rename(deployed.with_suffix('.hidden'))
    run('--run-bytecode',relocated/'app.obc',ok=False,contains='cannot read native manifest')
    deployed.with_suffix('.hidden').rename(deployed)
    image=(out/'app.obc').read_bytes()
    assert b'native/fixture/1.0.0/package.json' in image and str(package).encode() not in image
    # Unsafe deployment paths cannot redirect package writes.
    unsafe=work/'unsafe'; unsafe.mkdir(); (unsafe/'native').symlink_to(out/'native',target_is_directory=True)
    run('--compile',entry,unsafe/'app.obc',ok=False,contains='unsafe native package directory')
    # Requirements participate in the image integrity fingerprint.
    damaged=bytearray(image); at=damaged.index(b'native/fixture/1.0.0/package.json'); damaged[at] ^= 1
    (work/'damaged.obc').write_bytes(damaged)
    run('--run-bytecode',work/'damaged.obc',ok=False,contains='invalid')
    # Identical redeployment is harmless; changed version contents cannot overwrite.
    run('--compile',entry,out/'app.obc')
    deployed_adapter=out/'native/fixture/1.0.0/lib/adapter.so'
    deployed_adapter.write_bytes(b'different')
    run('--compile',entry,out/'app.obc',ok=False,contains='refusing to overwrite')
    for fields, message in [({'target':'wrong'},'target mismatch'),({'sdk':2},'invalid native package'),({'adapter':'../bad.so'},'invalid native package'),({'files':['../escape']},'invalid runtime file')]:
        mutate(**fields); run('-check',entry,ok=False,contains=message)
    manifest.write_text('['*65); run('-check',entry,ok=False,contains='nesting exceeds')
    manifest.write_text('{broken'); run('-check',entry,ok=False,contains='JSON')
    manifest.write_bytes(original)
    data=json.loads(original); data['exports'].append(data['exports'][0]); manifest.write_text(json.dumps(data))
    run('-check',entry,ok=False,contains='duplicate native export')
    manifest.write_bytes(original)
    data=json.loads(original); data['exports'][0]['abi_hash']='0000000000000001'; manifest.write_text(json.dumps(data))
    run('-check',entry,ok=False,contains='ABI')
    manifest.write_bytes(original)
    # Live descriptor must agree with metadata, even for an otherwise unused export.
    data=json.loads(original); data['exports'][-1]['signature']='(int) -> int'; manifest.write_text(json.dumps(data))
    minimal=package/'minimal.oby'; minimal.write_text('require := extern fixture_require(int condition)\nrequire(1)\n')
    run(minimal,ok=False,contains='do not match manifest')
    manifest.write_bytes(original)
    mutate(version='2.0.0'); run(entry,ok=False,contains='version'); manifest.write_bytes(original)
    project.write_text(json.dumps({'schema':1,'native_packages':['package.json','package.json']}))
    run('-check',entry,ok=False,contains='duplicate native package ID')
    project.write_text(json.dumps({'schema':1,'native_packages':['package.json']}))
    # Metadata stays readable when native code is unavailable. LSP hover uses it.
    adapter.rename(hidden)
    marker.unlink(missing_ok=True)
    def frame(method,params=None,id=None):
        obj={'jsonrpc':'2.0','method':method}
        if params is not None: obj['params']=params
        if id is not None: obj['id']=id
        body=json.dumps(obj).encode(); return f'Content-Length: {len(body)}\r\n\r\n'.encode()+body
    text=entry.read_text()
    request=(frame('initialize',{},1)+frame('initialized',{})+
        frame('textDocument/didOpen',{'textDocument':{'uri':entry.as_uri(),'languageId':'oby','version':1,'text':text}})+
        frame('workspace/didChangeWatchedFiles',{'changes':[{'uri':manifest.as_uri(),'type':2}]})+
        frame('textDocument/hover',{'textDocument':{'uri':entry.as_uri()},'position':{'line':2,'character':20}},4)+
        frame('textDocument/documentSymbol',{'textDocument':{'uri':entry.as_uri()}},2)+
        frame('shutdown',{},3)+frame('exit'))
    reply=run('--lsp',input=request)
    packets=reply.stdout.split(b'Content-Length: ')[1:]
    messages=[json.loads(packet.split(b'\r\n\r\n',1)[1]) for packet in packets]
    diagnostics=[m['params']['diagnostics'] for m in messages if m.get('method')=='textDocument/publishDiagnostics']
    assert diagnostics and all(not d for d in diagnostics),diagnostics
    assert any(m.get('id') == 4 and m.get('result') for m in messages),messages
    mutate(sdk=2)
    broken_reply=run('--lsp',input=request)
    assert b'native project:' in broken_reply.stdout,broken_reply.stdout
    manifest.write_bytes(original)
    assert not marker.exists(), 'LSP loaded native code'
    hidden.rename(adapter)
    # Unused packages are declaration-only even during execution.
    plain=package/'plain.oby'; plain.write_text('value := 42\n')
    run(plain)
    assert not marker.exists()
    # Dynamic entry-point errors are reported before running bytecode.
    bad=work/'bad.c'; bad.write_text('int unrelated(void) { return 0; }\n')
    subprocess.run(['gcc','-shared','-fPIC',str(bad),'-o',str(adapter)],check=True)
    run(entry,ok=False,contains='entry')
print(f'native project ok ({checks} checks)')

#!/usr/bin/env python3
"""Prepare pinned libclang18.1.1 authoring inputs and an independent C ABI oracle."""
from pathlib import Path
import argparse,ctypes,hashlib,json,platform,shutil,subprocess,urllib.request,zipfile
ROOT=Path(__file__).resolve().parents[2]
BASE=ROOT/'build/libclang'
VERSION='18.1.1'
HEADERS={'BuildSystem.h': '86499535ba7be756f76a2afdbe9249aed6ee85229c76832fd5db17480d7f1bf2', 'CXDiagnostic.h': '38ebaab016fd4faf9df6d2fc0c7e8dfffd8ae1740ae9126c077063a453b90afe', 'CXErrorCode.h': 'fbcc4225b3dd36e6cb1a90d26472522ccd9fe3d78e65b99d820181c9a624539b', 'CXFile.h': '5c23551b7a08863501c992bda30d4fcc1b928a6881eca693a82f17b11a739e3c', 'CXSourceLocation.h': 'e7933d26e763a579dddbd3bf20955433909ee24181206b2be0961d4179ac7eb9', 'CXString.h': 'f71944bf92e5dedc1541aa9bc741f32bfa2e4e9700c0fd283380f3eb1c1b7b66', 'ExternC.h': 'd64d9d58750dc7d240a8c35b3192d8801672200f3df3d6417695ae5e59c12cbc', 'Index.h': '15bcd5f87222fcdedb9e29668597ddf427f7de447a255858a9c7be4ce2145186', 'Platform.h': 'db1d532d5337b1e9087dcfd8fcec2e37fa257c362a26174c57fda2ae4a5e58aa'}
WHEEL_URL='https://files.pythonhosted.org/packages/1d/fc/716c1e62e512ef1c160e7984a73a5fc7df45166f2ff3f254e71c58076f7c/libclang-18.1.1-py2.py3-none-manylinux2010_x86_64.whl'
WHEEL_SHA256='c533091d8a3bbf7460a00cb6c1a71da93bffe148f172c7d03b1c31fbf8aa2a0b'
LIBRARY_SHA256='a8612b1c9a7125701277f63e5616f1d1eb9c91410c4bf195878067868c927f94'
ENTRY_POINTS='clang_createIndex clang_disposeIndex clang_parseTranslationUnit clang_disposeTranslationUnit clang_getTranslationUnitCursor clang_visitChildren clang_getCursorKind clang_getCursorSpelling clang_getCursorLocation clang_Location_isFromMainFile clang_getCursorType clang_getTypeSpelling clang_getCanonicalType clang_Type_getSizeOf clang_Type_getAlignOf clang_Cursor_getOffsetOfField clang_Cursor_getNumArguments clang_Cursor_getArgument clang_getCursorResultType clang_getCString clang_disposeString clang_getNumDiagnostics clang_getDiagnostic clang_formatDiagnostic clang_defaultDiagnosticDisplayOptions clang_getDiagnosticSeverity clang_disposeDiagnostic'.split()
def digest(path): return hashlib.sha256(path.read_bytes()).hexdigest()
def fetch(url,path,expected,offline):
    if path.is_file() and digest(path)==expected: return
    if offline: raise RuntimeError('missing or mismatched pinned input: '+str(path))
    data=urllib.request.urlopen(url,timeout=60).read()
    if hashlib.sha256(data).hexdigest()!=expected: raise RuntimeError('SHA256 mismatch: '+url)
    path.parent.mkdir(parents=True,exist_ok=True);path.write_bytes(data)
def prepare(offline=False):
    if platform.system()!='Linux' or platform.machine() not in ('x86_64','AMD64'):
        raise RuntimeError('initial libclang example requires x86-64 Linux, including WSL')
    include=BASE/'input';library_dir=include/'lib';library_dir.mkdir(parents=True,exist_ok=True)
    origins={}
    for name,expected in HEADERS.items():
        url=f'https://raw.githubusercontent.com/llvm/llvm-project/llvmorg-{VERSION}/clang/include/clang-c/{name}'
        fetch(url,include/'clang-c'/name,expected,offline);origins[name]={'url':url,'sha256':expected}
    library=library_dir/'libclang.so.18.1'
    license_file=library_dir/'LICENSE.TXT'
    if not library.exists() or digest(library)!=LIBRARY_SHA256 or not license_file.exists():
        cached=ROOT/'build/native-tools/clang/native/libclang.so'
        cached_license=ROOT/f'build/native-tools/libclang-{VERSION}.dist-info/LICENSE.TXT'
        if cached.exists() and digest(cached)==LIBRARY_SHA256 and cached_license.exists():
            shutil.copy2(cached,library);shutil.copy2(cached_license,license_file)
        else:
            archive=BASE/'downloads/libclang18.1.1.whl';fetch(WHEEL_URL,archive,WHEEL_SHA256,offline)
            with zipfile.ZipFile(archive) as package:
                candidates=[n for n in package.namelist() if n.endswith('/clang/native/libclang.so')]
                if len(candidates)!=1: raise RuntimeError('pinned wheel has unexpected library layout')
                data=package.read(candidates[0])
                if hashlib.sha256(data).hexdigest()!=LIBRARY_SHA256: raise RuntimeError('library hash mismatch')
                library.write_bytes(data)
                license_file.write_bytes(package.read(f'libclang-{VERSION}.dist-info/LICENSE.TXT'))
    if not license_file.exists(): raise RuntimeError('libclang license is missing; rerun preparation with intact inputs')
    native=ctypes.CDLL(str(library))
    for name in ENTRY_POINTS: getattr(native,name)
    class CXString(ctypes.Structure): _fields_=[('data',ctypes.c_void_p),('flags',ctypes.c_uint)]
    native.clang_getClangVersion.restype=CXString;native.clang_getCString.argtypes=[CXString];native.clang_getCString.restype=ctypes.c_char_p
    native.clang_disposeString.argtypes=[CXString]
    version=native.clang_getClangVersion()
    try: version_text=native.clang_getCString(version).decode()
    finally: native.clang_disposeString(version)
    if VERSION not in version_text: raise RuntimeError('unexpected runtime version: '+version_text)
    compiler_args=['-x','c','-std=c17','-target','x86_64-pc-linux-gnu']
    inputs={'version':VERSION,'runtime_version':version_text,'target':'x86_64-pc-linux-gnu',
        'headers':origins,'library':{'url':WHEEL_URL,'wheel_sha256':WHEEL_SHA256,'sha256':LIBRARY_SHA256},
        'compiler_arguments':compiler_args,'clang_resource_directory':None,
        'include_paths':[str(include)],'required_exports':ENTRY_POINTS,'license_sha256':digest(license_file)}
    (BASE/'inputs.json').write_text(json.dumps(inputs,indent=2,sort_keys=True)+'\n')
    oracle=BASE/'layout-oracle'
    subprocess.run(['gcc','-std=c17','-Wall','-Wextra','-Werror','-I',str(include),
        str(ROOT/'tests/fixtures/libclang/layout.c'),str(library),'-Wl,-rpath,'+str(library_dir),'-o',str(oracle)],check=True)
    result=subprocess.run([str(oracle),str(ROOT/'tests/fixtures/libclang/input.h')],capture_output=True,text=True,check=True)
    (BASE/'oracle.txt').write_text(result.stdout)
    print(result.stdout,end='');print('Pinned inputs recorded in '+str(BASE/'inputs.json'))
    return include,library
if __name__=='__main__':
    parser=argparse.ArgumentParser(description=__doc__);parser.add_argument('--offline',action='store_true');args=parser.parse_args()
    prepare(args.offline)

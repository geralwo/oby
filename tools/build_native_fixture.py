"""Build the handwritten SDK fixture and declaration manifest for CLI tests/use."""
from pathlib import Path
import json,subprocess,sys,shutil
root=Path(__file__).resolve().parent.parent
output=Path(sys.argv[1] if len(sys.argv)>1 else root/'build/native-fixture').resolve()
(output/'lib').mkdir(parents=True,exist_ok=True)
flags=['-std=c17','-Wall','-Wextra','-Werror','-pedantic','-O2','-fwrapv','-pthread','-I'+str(root/'include')]
fixture=root/'tests/fixtures/native_sdk'
def run(args): subprocess.run(args,check=True,cwd=root)
run(['gcc',*flags,'-fPIC','-shared',str(fixture/'fixture.c'),'-o',str(output/'lib/libfixture.so')])
run(['gcc',*flags,'-fPIC','-DOBY_NATIVE_LOADER_MARKER','-c',str(fixture/'adapter.c'),'-o',str(output/'adapter.o')])
run(['gcc',*flags,'-shared',str(output/'adapter.o'),'-L'+str(output/'lib'),'-lfixture','-Wl,-rpath,$ORIGIN','-o',str(output/'lib/adapter.so')])
run(['gcc',*flags,str(root/'tools/native_manifest.c'),str(root/'src/interface/native_abi.c'),str(root/'src/native/library.c'),str(output/'adapter.o'),'-L'+str(output/'lib'),'-lfixture','-Wl,-rpath,$ORIGIN/lib','-ldl','-o',str(output/'native_manifest')])
manifest=subprocess.check_output([str(output/'native_manifest'),'bindings.oby','lib/adapter.so','lib/libfixture.so'],cwd=root)
json.loads(manifest)
(output/'package.json').write_bytes(manifest)
(output/'oby.project.json').write_text(json.dumps({'schema':1,'native_packages':['package.json']},indent=2)+'\n')
for name in ['bindings.oby','example.oby']: shutil.copy2(fixture/name,output/name)
print(output)

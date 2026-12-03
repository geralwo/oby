"""Build the upstream test library and copy pre-generated, adapter-free bindings."""
from pathlib import Path
import shutil, subprocess, sys
root=Path(__file__).resolve().parent.parent
output=Path(sys.argv[1] if len(sys.argv)>1 else root/'build/native-ffi-fixture').resolve()
(output/'lib').mkdir(parents=True,exist_ok=True)
subprocess.run(['gcc','-std=c17','-Wall','-Wextra','-Werror','-pedantic','-O2','-fwrapv','-pthread','-fPIC','-DOBY_FOREIGN_MARKER','-shared',str(root/'tests/fixtures/native_sdk/fixture.c'),'-o',str(output/'lib/libfixture.so')],check=True)
for name in ['package.json','bindings.oby','example.oby']:
    shutil.copy2(root/'tests/fixtures/native_ffi'/name,output/name)
(output/'oby.project.json').write_text('{"schema":1,"native_packages":["package.json"]}\n')
print(output)

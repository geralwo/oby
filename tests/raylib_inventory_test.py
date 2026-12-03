"""Exercise API inventories against an independently compiled C fixture."""
import importlib.util
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile

root = Path(__file__).resolve().parents[1]
clang_path = Path(os.environ.get("OBY_LIBCLANG_PYTHON_PATH", root / "build/native-tools"))
sys.path.insert(0, str(clang_path))
if importlib.util.find_spec("clang") is None:
    print("raylib inventory checks skipped: install libclang or set OBY_LIBCLANG_PYTHON_PATH")
    sys.exit(0)

spec = importlib.util.spec_from_file_location("raylib_inventory", root / "examples/raylib/inventory.py")
module = importlib.util.module_from_spec(spec)
spec.loader.exec_module(module)

assert module.binding_functions('''
// ignored_call()
Fake := "extern \\"C\\" \\"libfake.so\\" { fake() }"
Fixture := extern "C" "libfixture.so" {
    Point := struct {
        float x
        ::new := () -> Point {
            helper_call()
            return [0]
        }
    }
    plain(
        Point point
    ) -> int
}
outside := () { outside_call() }
extern "C" "libother.so" { other() }
''') == {"plain", "other"}

with tempfile.TemporaryDirectory(prefix="raylib-inventory-", dir=root / "build") as temporary:
    work = Path(temporary)
    header = work / "fixture.h"
    header.write_text('''#include <stdbool.h>
#define VALUE 42
#define ALIAS VALUE
#define LABEL "fixture"
#define EXPAND(x) (x)
#ifdef EXTRA_API
int extra_api(void);
#endif
typedef enum { FIRST = -1, SECOND = 42 } Kind;
typedef struct { float x; } Point;
typedef Point PointAlias;
typedef struct { bool hit; unsigned short indices[3]; } Mixed;
typedef int (*Callback)(int value);
int plain(Point point);
bool boolean_result(void);
void complex_value(Mixed value);
void typed_enum(Kind value);
void callback(Callback value);
void variadic(const char *format, ...);
int missing(void);
''')
    source = work / "fixture.c"
    # A constructor would leave a marker if the inventory accidentally loaded
    # the library. Export inspection and header parsing must never execute it.
    marker = work / "loaded"
    source.write_text('''#include "fixture.h"
#include <stdio.h>
#include <stdlib.h>
__attribute__((constructor)) static void loaded(void) {
    const char *path = getenv("OBY_INVENTORY_MARKER");
    if (path) { FILE *f = fopen(path, "w"); if (f) fclose(f); }
}
int plain(Point p) { return (int)p.x; }
bool boolean_result(void) { return true; }
void complex_value(Mixed v) { (void)v; }
void typed_enum(Kind v) { (void)v; }
void callback(Callback cb) { (void)cb; }
void variadic(const char *format, ...) { (void)format; }
''')
    library = work / "libfixture.so"
    subprocess.run(["gcc", "-std=c17", "-fPIC", "-shared", str(source), "-o", str(library)], check=True)
    binding = work / "binding.oby"
    binding.write_text('''Fixture := extern "C" "libfixture.so" {
    Point := struct { float x }
    plain(Point point) -> int
    boolean_result() -> byte
    stale() -> int
}
''')
    command = [sys.executable, str(root / "examples/raylib/inventory.py"),
               "--header", str(header), "--library", str(library),
               "--binding", str(binding), "--clang-python-path", str(clang_path)]
    output = work / "report.json"
    env = dict(os.environ, OBY_INVENTORY_MARKER=str(marker))
    result = subprocess.run([*command, "--output", str(output)], env=env,
                            capture_output=True, text=True, timeout=30)
    assert result.returncode == 0, result.stderr
    report_bytes = output.read_bytes()
    report = json.loads(report_bytes)
    functions = {f["name"]: f for f in report["functions"]}
    types = {t["name"]: t for t in report["types"]}
    assert report["summary"]["functions"] == 7
    assert report["summary"]["bound_functions"] == 2
    assert report["summary"]["missing_exports"] == ["missing"]
    assert report["summary"]["unknown_bindings"] == ["stale"]
    assert not functions["plain"]["requires"]
    assert not functions["boolean_result"]["requires"]
    assert functions["complex_value"]["requires"] == ["c_bool", "inline_array", "integer_width"]
    assert functions["callback"]["requires"] == ["function_pointer"]
    assert functions["variadic"]["requires"] == ["variadic_call"]
    assert functions["typed_enum"]["requires"] == ["enum_type"]
    assert types["PointAlias"]["fields"] == types["Point"]["fields"]
    assert types["Mixed"]["fields"][1]["offset_bits"] == 16
    assert not marker.exists(), "inventory loaded the native library"
    again = subprocess.run([*command, "--output", str(output)], env=env,
                           capture_output=True, text=True, timeout=30)
    assert again.returncode == 0, again.stderr
    assert output.read_bytes() == report_bytes, "inventory is not deterministic"
    modified = module.inventory(header, library, binding, clang_args=["-DEXTRA_API"],
                                clang_python_path=clang_path)
    assert modified["summary"]["missing_exports"] == ["extra_api", "missing"]
    macros = {m["name"]: m for m in report["macros"]}
    assert macros["EXPAND"]["kind"] == "function_like_macro"
    assert macros["VALUE"]["kind"] == "numeric_constant"
    assert macros["LABEL"]["kind"] == "string_constant"
    assert macros["ALIAS"]["kind"] == "alias"
    assert report["enums"][0]["members"] == [
        {"name": "FIRST", "value": -1}, {"name": "SECOND", "value": 42}]
    header.write_text("this is not valid C;\n")
    rejected = subprocess.run([*command, "--output", str(work / "invalid.json")], env=env,
                              capture_output=True, text=True, timeout=30)
    assert rejected.returncode != 0 and not (work / "invalid.json").exists()

print("raylib inventory ok (coverage, C layouts, ABI blockers, symbols, preprocessing, determinism, no loading)")

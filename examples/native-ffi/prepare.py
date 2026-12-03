"""Generate this example's bindings from the fixture header and shared library."""
import argparse
import json
from pathlib import Path
import subprocess
import sys

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent.parent
HEADER = ROOT / "tests/fixtures/native_sdk/fixture.h"
FUNCTIONS = [
    "fixture_shift", "fixture_session_create", "fixture_session_destroy",
    "fixture_widget_create", "fixture_widget_value", "fixture_widget_destroy",
    "fixture_label", "fixture_label_release", "fixture_sum", "fixture_invert", "fixture_stats",
]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--library", type=Path, help="use an existing libfixture.so instead of building the demo library")
    args = parser.parse_args()
    library = args.library.resolve() if args.library else ROOT / "build/native-ffi-example/libfixture.so"
    if not args.library:
        # This builds the upstream demo library, not a binding adapter.
        library.parent.mkdir(parents=True, exist_ok=True)
        subprocess.run([
            "gcc", "-std=c17", "-O2", "-fPIC", "-shared", "-pthread",
            str(HEADER.with_suffix(".c")), "-o", str(library),
        ], check=True)
    command = [
        sys.executable, str(ROOT / "tools/bindgen.py"),
        "--header", str(HEADER), "--library", str(library),
        "--output", str(HERE / "vendor/fixture"),
        "--id", "ffi-example", "--version", "1.0.0",
    ]
    for name in FUNCTIONS:
        command.extend(["--function", name])
    subprocess.run(command, cwd=ROOT, check=True)
    old_manifest = HERE / "vendor/fixture/package.json"
    if old_manifest.exists():
        previous = json.loads(old_manifest.read_text())
        if previous.get("id") == "ffi-example" and previous.get("backend") == "libffi":
            old_manifest.unlink()
    print("Run: build/oby examples/native-ffi/main.oby")


if __name__ == "__main__":
    main()

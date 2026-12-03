"""Run the raylib demo briefly as source, bytecode and a relocated bundle (needs a display)."""
from pathlib import Path
import re
import shutil
import struct
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent.parent
OBY = ROOT / "build/oby"
OUTPUT = ROOT / "build/raylib/verification"


def run(*arguments):
    result = subprocess.run(list(map(str, arguments)), cwd=ROOT, capture_output=True,
                            text=True, timeout=40)
    if result.returncode:
        raise RuntimeError(f"Command failed: {arguments}\n{result.stdout}\n{result.stderr}")
    return result.stdout


def main():
    if not (HERE / "vendor/raylib/bindings.oby").is_file():
        raise RuntimeError("Run python3 examples/raylib/prepare.py first")
    OUTPUT.mkdir(parents=True, exist_ok=True)
    source = (HERE / "main.oby").read_text()
    source = source.replace('use "vendor/', 'use "../vendor/', 1)
    source = re.sub(r"(?m)^int max_frames = .*", "int max_frames = 60", source, count=1)
    source = re.sub(r"(?m)^String screenshot_path = .*",
                    'String screenshot_path = "build/raylib/verification/screenshot.png"', source, count=1)
    # The real example is never modified. The temporary entry imports the same
    # bindings and exits its ordinary event loop after one second.
    with tempfile.TemporaryDirectory(prefix=".verify-", dir=HERE) as temporary:
        entry = Path(temporary) / "main.oby"
        entry.write_text(source)
        run(OBY, "-check", entry)
        expected = "raylib example closed after 60 frames."
        assert expected in run(OBY, entry)
        run(OBY, "--compile", entry, OUTPUT / "app.obc")
        run(OBY, "--bundle", entry, OUTPUT / "app")
    assert expected in run(OBY, "--run-bytecode", OUTPUT / "app.obc")
    assert not list(OUTPUT.rglob("*.json")), "unexpected JSON sidecars"
    with tempfile.TemporaryDirectory(prefix="raylib-relocated-", dir=ROOT / "build") as temporary:
        relocated = Path(temporary) / "dist"
        shutil.copytree(OUTPUT, relocated)
        assert expected in run(relocated / "app")
    screenshot = OUTPUT / "screenshot.png"
    data = screenshot.read_bytes()
    assert data[:8] == b"\x89PNG\r\n\x1a\n" and len(data) > 1024
    width, height = struct.unpack(">II", data[16:24])
    print(f"raylib verified: source, bytecode and relocated bundle; screenshot {width}x{height}")
    print(screenshot)


if __name__ == "__main__":
    main()

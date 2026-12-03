"""Download raylib 6.2 and generate a small self-contained Oby binding (Linux/WSL)."""
import argparse
import hashlib
import os
from pathlib import Path, PurePosixPath
import platform
import shutil
import subprocess
import sys
import tarfile
import urllib.request

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent.parent
CACHE = ROOT / "build/raylib"
OUTPUT = HERE / "vendor/raylib"
VERSION = "6.2"
COMMIT = "02566453880e06bec97f5b8160fa6fe1e98397ca"
BINARY_URL = f"https://github.com/raysan5/raylib/releases/download/{VERSION}/raylib-{VERSION}_linux_amd64.tar.gz"
BINARY_SHA256 = "586bbc32f3596d439382b1c5dbc6c1c573eb7e1d00fe92be7d4deb116883720d"
SOURCE_URL = f"https://codeload.github.com/raysan5/raylib/tar.gz/{COMMIT}"
SOURCE_SHA256 = "46d2b8ab1960480d197d84e6d01620c1d920603c2970169c8964d5e6f7a1085a"
FUNCTIONS = [
    "SetTraceLogLevel", "SetConfigFlags", "InitWindow", "IsWindowReady",
    "WindowShouldClose", "CloseWindow", "SetWindowMinSize", "SetTargetFPS",
    "GetFrameTime", "GetScreenWidth", "GetScreenHeight", "BeginDrawing",
    "EndDrawing", "ClearBackground", "DrawText", "DrawFPS", "DrawLine",
    "DrawRectangleRounded", "DrawCircleV", "DrawCircleLinesV", "DrawLineEx",
    "GetMousePosition", "IsKeyDown", "IsKeyPressed", "IsMouseButtonDown",
    "CheckCollisionPointCircle", "TakeScreenshot",
]


def download(url, destination, expected):
    if destination.exists() and hashlib.sha256(destination.read_bytes()).hexdigest() == expected:
        return destination
    destination.parent.mkdir(parents=True, exist_ok=True)
    temporary = destination.with_suffix(destination.suffix + ".download")
    print(f"Downloading {url}", flush=True)
    try:
        request = urllib.request.Request(url, headers={"User-Agent": "Oby-raylib-example"})
        with urllib.request.urlopen(request, timeout=90) as response, temporary.open("wb") as output:
            shutil.copyfileobj(response, output)
        if hashlib.sha256(temporary.read_bytes()).hexdigest() != expected:
            raise RuntimeError(f"SHA-256 mismatch for {url}")
        temporary.replace(destination)
    finally:
        temporary.unlink(missing_ok=True)
    return destination


def unpack_file(archive, member_name, destination):
    member = archive.getmember(member_name)
    if not member.isfile():
        raise RuntimeError(f"Expected a regular archive file: {member_name}")
    destination.parent.mkdir(parents=True, exist_ok=True)
    with archive.extractfile(member) as source, destination.open("wb") as output:
        shutil.copyfileobj(source, output)


def prebuilt():
    archive_path = download(BINARY_URL, CACHE / f"raylib-{VERSION}_linux_amd64.tar.gz", BINARY_SHA256)
    directory = CACHE / "prebuilt"
    prefix = f"raylib-{VERSION}_linux_amd64"
    with tarfile.open(archive_path) as archive:
        for name in ["include/raylib.h", "lib/libraylib.so.6.2.0", "LICENSE"]:
            unpack_file(archive, prefix + "/" + name, directory / name)
    library = directory / "lib/libraylib.so.6.2.0"
    result = subprocess.run(["ldd", str(library)], capture_output=True, text=True, check=False)
    if result.returncode or "not found" in result.stdout + result.stderr:
        print("The prebuilt library is incompatible with this system; building upstream raylib locally.", flush=True)
        return None
    return directory / "include/raylib.h", library, directory / "LICENSE"


def build_source(jobs):
    archive_path = download(SOURCE_URL, CACHE / f"raylib-{VERSION}-source.tar.gz", SOURCE_SHA256)
    directory = CACHE / f"raylib-{COMMIT}"
    # Only the upstream build sources and license are needed. Do not extract
    # archive links or allow any member to escape the local download directory.
    with tarfile.open(archive_path) as archive:
        for member in archive.getmembers():
            parts = PurePosixPath(member.name).parts
            if not parts or parts[0] != directory.name:
                continue
            if len(parts) < 2 or (parts[1] != "src" and parts[1:] != ("LICENSE",)):
                continue
            destination = CACHE.joinpath(*parts)
            if not destination.resolve().is_relative_to(CACHE.resolve()):
                raise RuntimeError(f"Unsafe source archive path: {member.name}")
            if member.isdir():
                destination.mkdir(parents=True, exist_ok=True)
            elif member.isfile():
                # Preserve cached mtimes for make's incremental builds.
                if not destination.exists():
                    unpack_file(archive, member.name, destination)
            else:
                raise RuntimeError(f"Unsupported source archive entry: {member.name}")
    command = ["make", "-C", str(directory / "src"), "PLATFORM=PLATFORM_DESKTOP",
               "RAYLIB_LIBTYPE=SHARED", "RAYLIB_BUILD_MODE=RELEASE", f"-j{jobs}"]
    print("Building the upstream shared library (no C binding adapter).", flush=True)
    subprocess.run(command, check=True)
    return directory / "src/raylib.h", directory / "src/libraylib.so.6.2.0", directory / "LICENSE"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build-from-source", action="store_true", help="skip the prebuilt library and build the pinned upstream source")
    parser.add_argument("--header", type=Path, help="use your own raylib header (requires --library)")
    parser.add_argument("--library", type=Path, help="use your own matching shared library (requires --header)")
    parser.add_argument("--jobs", type=int, default=min(os.cpu_count() or 2, 8))
    args = parser.parse_args()
    if platform.system() != "Linux" or platform.machine() not in ("x86_64", "AMD64"):
        parser.error("this example currently targets x86-64 Linux, including WSL 2; run preparation inside WSL")
    if bool(args.header) != bool(args.library):
        parser.error("--header and --library must be supplied together")
    if args.jobs < 1:
        parser.error("--jobs must be positive")
    if args.header:
        header, library, license_path = args.header.resolve(), args.library.resolve(), None
    else:
        prepared = None if args.build_from_source else prebuilt()
        header, library, license_path = prepared or build_source(args.jobs)
    command = [sys.executable, str(ROOT / "tools/bindgen.py"), "--header", str(header),
               "--library", str(library), "--output", str(OUTPUT), "--namespace", "Raylib"]
    for function in FUNCTIONS:
        command.extend(["--function", function])
    subprocess.run(command, cwd=ROOT, check=True)
    if license_path:
        shutil.copy2(license_path, OUTPUT / "LICENSE")
    print("Prepared raylib 6.2. Run from the repository root:")
    print("  build/oby examples/raylib/main.oby")


if __name__ == "__main__":
    try:
        main()
    except (OSError, RuntimeError, subprocess.CalledProcessError) as error:
        sys.exit(f"raylib preparation failed: {error}")

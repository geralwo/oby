# Raylib window from Oby

An interactive bouncing-ball demo written entirely in Oby. It uses generated
bindings and the real raylib shared library, without a C adapter or JSON
configuration. The window supports resizing, keyboard input, mouse attraction,
pause/reset and an optional screenshot.

The example pins [raylib 6.2](https://github.com/raysan5/raylib/releases/tag/6.2)
and checks SHA-256 hashes of its official binary and source downloads.

## Prepare and run (x86-64 Linux / WSL 2)

From the repository root, inside Linux/WSL:

```sh
bash compile.sh
python3 examples/raylib/prepare.py
build/oby examples/raylib/main.oby
```

With WSLg, the window appears on your Windows desktop. Preparation first tries
the official Linux shared library. If it is incompatible with the installed
system libraries, it downloads the pinned source and builds upstream raylib
locally using its Makefile. That fallback is needed on this project's Debian 12
WSL setup because the official binary requires GLIBC 2.38.

Preparation needs Python and libclang (the repository's `build/native-tools`
installation is detected automatically). Otherwise install the author tool with
`python3 -m pip install libclang==18.1.1`, or select an existing installation with
`OBY_LIBCLANG_PYTHON_PATH`. Source builds additionally need GCC, Make and the
graphics development libraries. On Debian/Ubuntu these are:

```sh
sudo apt install build-essential libx11-dev libxrandr-dev libxi-dev libxcursor-dev libxinerama-dev libgl1-mesa-dev
```

You can force the upstream source build:

```sh
python3 examples/raylib/prepare.py --build-from-source
```

Or supply a matching header and already compiled library:

```sh
python3 examples/raylib/prepare.py --header /path/to/raylib.h --library /path/to/libraylib.so
```

Downloads and source build products stay under `build/raylib/`. The generated
consumer package stays under the example's ignored `vendor/raylib/` directory:

```text
vendor/raylib/
  bindings.oby
  lib/libraylib.so.6.2.0
  LICENSE
```

The library filename can differ when supplying your own binary. Consumers need
only Oby and the prepared package, with the appropriate system graphics
libraries and display. They need no compiler, header parser or JSON files.
Copy the upstream license too; it is included automatically for downloads.

## Controls and configuration

- Arrow keys steer the ball.
- Hold the left mouse button to attract it toward the cursor.
- Space pauses; R resets; Escape or the window close button exits.

The variables at the top of `main.oby` configure the initial window dimensions,
frame limit and screenshot destination. `max_frames = 0` runs until closed.
Setting `screenshot_path` saves a PNG before releasing the window. Relative
screenshot paths resolve against the working directory.

## How the binding works

The application imports one file:

```oby
use "vendor/raylib/bindings.oby"
```

That file contains a named `Raylib := extern "C" ...` block. Calls use
`Raylib::InitWindow(...)`, `Raylib::DrawText(...)`, and so on. Its ordinary struct
definitions are `Raylib::Color`, `Raylib::Vector2` and `Raylib::Rectangle`, keeping
the generated names out of global scope. Preparation passes `--namespace Raylib`
to the binding generator. They pass by value using
the C ABI through libffi. String arguments explicitly use `.to_cstr()`; their
backing Strings stay alive for the call.

The selected window/input/collision queries return C `bool`. Newly generated
bindings use the native Oby `bool` type for C boolean results, parameters and
fields. Older bindings spelling results as `byte` and the demo's explicit zero
comparisons remain compatible. Keyboard/window constants are spelled out beside their uses because
header enum/macro constant generation remains separate work. This is a focused
27-function binding, rather than a complete raylib API package.

## Verify and bundle

To audit the full header independently of this demo's small binding, run this
after preparation (or provide your own matching header and library):

```sh
python3 examples/raylib/inventory.py \
  --header build/raylib/raylib.h \
  --library examples/games/FactionWars/vendor/raylib/lib/libraylib.so.6.2.0 \
  --binding examples/games/FactionWars/vendor/raylib/raylib.oby \
  --output build/raylib/full-api-inventory.json
```

The header above is a cached research input. If it is absent, use
`build/raylib/prebuilt/include/raylib.h` after normal preparation, or
`build/raylib/raylib-02566453880e06bec97f5b8160fa6fe1e98397ca/src/raylib.h`
after a source build. The library and binding arguments select the current
FactionWars package; use the corresponding files from `examples/raylib/vendor/`
to audit the demo instead.

The inventory records input hashes, all public functions/typedefs/enums/macros,
struct field offsets, missing exports, current native declarations, and known
bindgen type blockers. Counts of blockers overlap. It parses the configured C
header with libclang and inspects the dynamic symbol table with `nm`; it never
loads raylib or opens a window. An exported symbol alone does not establish ABI
compatibility, lifetime safety, or complete generator support.

This opens three short-lived windows, checks source/raw-bytecode/bundled
execution, runs the bundle from another directory, and leaves a screenshot under
`build/raylib/verification/`:

```sh
python3 examples/raylib/verify.py
```

For a normal executable that runs until closed:

```sh
mkdir -p build/raylib/dist
build/oby --bundle examples/raylib/main.oby build/raylib/dist/demo
cp examples/raylib/vendor/raylib/LICENSE build/raylib/dist/LICENSE-raylib.txt
build/raylib/dist/demo
```

Distribute the whole `dist` directory, including `native/` and the raylib license.
The executable contains the VM, bytecode, native declarations and libffi; raylib
remains a separate shared library. This workflow targets Linux/WSL, not a native
Windows executable.

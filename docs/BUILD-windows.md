# Building on Windows

PokeLA-Victor is built from an **MSYS2 UCRT64** shell with clang, lld,
make, Python 3.12 and the .NET 8 SDK. The release build produces
`PokeLA-Victor-windows-x64.zip`, a folder with `PokeLA-Victor.exe` and its
helpers. No game code or game files are included: the start screen builds the
game from the player's own files.

## One-time setup

From PowerShell in the repository root:

```powershell
powershell -ExecutionPolicy Bypass -File tools\setup_windows.ps1
```

This installs MSYS2 and the UCRT64 toolchain packages (clang, lld, make,
SDL3, FFmpeg, Vulkan headers/loader, shaderc, VMA, nasm), Python 3.12, the
tools virtualenv, and configures LF line endings so the bash scripts work.

For a release build you also need the **.NET 8 SDK** (`dotnet` on `PATH`).
The release script downloads Zig, the XeSS runtime SDK, the LGPL FFmpeg build
and the Python packages used by its frozen helpers on first use.

Open an **MSYS2 UCRT64** shell (or put `C:\msys64\ucrt64\bin` and
`C:\msys64\usr\bin` first on `PATH`) and from the repository root run the
build.

## Release build

```bash
# Produces build/dist-za/PokeLA-Victor/
bash tools/za/dist.sh

# Also creates build/dist-za/PokeLA-Victor-windows-x64.zip
ZIP=1 bash tools/za/dist.sh
```

The release app is `PokeLA-Victor.exe` with `PokeLA-Victor.dll.a`, built in
`build/za-dist/` with `RELEASE=1`, `GENARCH=-march=x86-64-v3` and
`GENOPT="-O1 -DGUEST_VOLATILE"`. The package also contains the frozen
generator (`lasgen/`), button prompt helper (`zaprompts/`), the slimmed Zig
compiler, `zaimport/`, `gamelib-src/`, the LGPL FFmpeg DLLs, fonts, icons,
`recomplauncher.json`, `licenses/` and the player docs.

Set `EXTRACTOR=1` to also build and include the optional standalone
PokeL-Extractor. The default package has no game code and no game files.

## Development build

Game code (if you want it linked into a local development library) comes
from your own legally dumped files, never committed. Put the extracted
game files in `extracted/` and generate the C sources:

```bash
make gen
```

Build the application (no game code linked in):

```bash
make -j"$(nproc)" B=build/za-dist DEPS="$PWD/build/deps-win" RELEASE=1 \
  GENARCH=-march=x86-64-v3 GENOPT="-O1 -DGUEST_VOLATILE" \
  build/za-dist/PokeLA-Victor.exe
```

Use `make runtime-objs` to rebuild only the host runtime objects, or run the
Windows tests from the repository root with the Python in `tools/venv`:

```bash
tools/venv/Scripts/python.exe tools/test_release.py
tools/venv/Scripts/python.exe tools/test_launcher_package.py build/dist-za/PokeLA-Victor
```

`build/deps-win` is built by `tools/build_deps_windows.sh` (called from
`tools/za/dist.sh`): an LGPL FFmpeg build, without GPL codecs. The release
script checks that no `x264`/`x265`/`xvid` libraries are packaged.

The program runs in portable mode next to the executable: the data folder,
`logs/`, saves, mods and settings live beside `PokeLA-Victor.exe`. Keep it in
a writable folder outside protected system directories.

## Notes

- The game code is compiled on the player's machine at first launch by the
  bundled `lasgen` and `zig`; the app binary itself must never contain game
  code (`nm` check in `tools/za/dist.sh`).
- Changing generator sources, `runtime/cpu.h`, `runtime/simd.h`,
  `runtime/gamelib.h` or `runtime/hle/hle_symbols.txt` changes `GAMELIB_ID`,
  which makes players recompile the game code. Prefer runtime/UI changes when
  possible.
- Tests are not run by CI for every script; see `tools/test_*` and
  [releases](releases.md) for the release workflow.

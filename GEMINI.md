# PokeLA-Victor: Developer & Architecture Guide

Native PC port and static recompiler for **Pokémon Legends: Arceus 1.1.1**,
maintained by [retropcp](https://github.com/retropcp/PokeLA-Victor). It is a
fork of [PokeL-ARecomp](https://github.com/fabioschmidt01/PokeL-ARecomp)
v0.27.2 with selected v0.27.3 fixes, derived from LAS Recomp by Peiikai.

The Switch's ARM64 code is translated ahead-of-time to C, then compiled
natively (x86-64 and others); the runtime re-implements the Horizon microkernel
and the NVN graphics layer on **Vulkan** (plus Metal on macOS). Game files,
keys, saves and generated code are never shipped or committed.

## Supported game

| Attribute | Value |
| --- | --- |
| Title | Pokémon Legends: Arceus (PLA) |
| Base Title ID | `01001F5010DFA000` |
| Update Title ID | `01001F5010DFA800` |
| Supported version | **1.1.1** (Update `v262144`) |
| `main` build ID | `AEE8F150DDA1B5A8` |
| Guest modules | `main`, `sdk`, `subsdk0`, `subsdk1` |

## Branches and releases

- `main` — official releases only.
- `dev-main-rel` — bug fixes and small improvements for the next release.
- `dev-main-exp` — experimental features and larger changes.

Open pull requests against the matching branch (see `CONTRIBUTING.md`). The
GitHub Actions workflow `.github/workflows/build-all.yml` builds Windows and
Linux packages; pushes to `main` publish a release, other branches produce
test artifacts. Release notes live in `.github/RELEASE_NOTES.md`; global
project docs and license notices are indexed from `README.md` and
`licenses/README.md`.

## Platform features

- Static recompilation, build cache/resume and on-demand first-launch build
  (`runtime/gamebuild.c`, `runtime/build_cache.cpp`, `runtime/gamelib.c`).
- Vulkan renderer with Maxwell shader translation, pipeline/descriptor reuse,
  texture unpacking, shader preparation and memory-page tracking
  (`runtime/nvn/`, `runtime/nvn/vulkan/`, `runtime/nvn/maxwell/`).
- CPU and GPU scaling: dynamic texture unpack worker counts and high-VRAM
  device memory handling in `runtime/nvn/vulkan/textures.c` and `device.c`.
- Intel XeSS, AMD FSR 2/3, SMAA and MetalFX upscaling/anti-aliasing support
  (`third_party/xess/`, `third_party/fsr2/`, `third_party/fidelityfx-fsr3/`,
  `third_party/smaa/`, `runtime/nvn/vulkan/`).
- Launcher and in-game UI: `runtime/ui/launcher.mm` (start screen with
  Home / Mods / Saves / Settings / About tabs, game-file setup, save import,
  update check, log saving) and `runtime/ui/menu.mm` (F1 settings menu).
- Mods and saves: `runtime/services/fs.c` (LayeredFS mods, RomFS, save
  backups).
- Crash reporting: `runtime/crash_report.c` gathers logs and opens a
  prefilled GitHub bug report; `runtime/ui/launcher.mm`'s About page also
  opens a prefilled report.

## Repository layout

```
.github/
  ISSUE_TEMPLATE/            # bug report form and links
  workflows/build-all.yml    # Windows ZIP + Linux AppImage/tarball CI
docs/                        # user and maintainer docs
fonts/README.md              # system font notes (no game fonts shipped)
licenses/                    # upstream/standalone notices (third_party/ keeps its own)
runtime/
  gamebuild.c                # orchestrates first-launch game build
  build_cache.cpp            # cached build reuse/resume
  loader.c / main.c          # NSO loader and entry
  kernel.c                   # threads, locks, memory map, SVCs
  paths.c                    # data root and resources
  services/fs.c              # RomFS, mods, saves
  crash_report.c             # crash dialog and prefilled issue URL
  hle/                       # HLE hooks and implementations
  nvn/                       # render queue, shaders, textures, Vulkan
  platform/                  # Windows / Linux / macOS OS layers
  ui/                        # start screen and F1 menu
third_party/                 # vendored libraries (own licenses retained)
tools/
  gen.py / lifter.py / ...   # ARM64 -> C generator passes
  zaimport/                  # C#/.NET NSP/XCI importer
  PokeL-Extractor/           # optional standalone extractor
  za/                        # build/release and diagnostic scripts
  test_*.py / test_*.sh      # unit and integration checks
```

## Building (use relative paths from the repo root)

### Windows

One-time setup from PowerShell:

```powershell
powershell -ExecutionPolicy Bypass -File tools\setup_windows.ps1
```

Release package from an MSYS2 UCRT64 shell:

```bash
ZIP=1 bash tools/za/dist.sh
```

Output: `build/dist-za/PokeLA-Victor/` and
`build/dist-za/PokeLA-Victor-windows-x64.zip`. Details: `docs/BUILD-windows.md`.

### Linux

Native build:

```bash
tools/za/build-linux.sh
GAME=1 tools/za/build-linux.sh   # also build game code from extracted/exefs
```

Release (AppImage + tarball):

```bash
tools/za/dist-linux.sh
```

Output: `build/dist/PokeLA-Victor-<version>-linux-x86_64.AppImage` and
`.tar.gz`. Details: `docs/linux.md`.

### Notes

- `GAMELIB_ID` in the Makefile hashes generator sources and public headers;
  changes force every player to recompile game code (10–30 minutes). Prefer
  runtime/UI changes when possible.
- Keep LF line endings (`core.autocrlf=false`).
- Keep game files, keys, saves, generated code and shader caches out of
  commits and bug reports.
- Never call `vkCmd*` directly from translation code: use the `rec_*` wrappers
  in `runtime/nvn/vulkan/record.c`.

## Useful commands

Inspect a legal local dump (paths are user-supplied; never commit output):

```powershell
dotnet run --project tools/zaimport -- `
  --title-keys "<path>/title.keys" `
  "<path>/prod.keys" `
  "extracted" `
  "<base-game>.nsp" `
  "<arceus-1.1.1-update>.nsp"
```

Quick checks:

```bash
python tools/test_release.py
python tools/test_launcher_package.py build/dist-za/PokeLA-Victor
bash tools/test_translate.sh
python tools/test_simd.py
python tools/test_lift.py
```

Follow CI:

```bash
gh run list
gh run watch <run-id>
```

## In-game keys

- **F1 / Esc**: open/close settings menu.
- **F9**: dump next frame passes.
- **F10**: cycle performance overlay.
- **F11 / Alt+Enter**: toggle fullscreen.
- **F12**: save screenshot to `screenshots/`.

## Testing and debugging

- Test runs ignore keyboard/controller; warn the user before launching one and
  don't kill their running game.
- `tools/za/perf-win.sh` runs on a scratch copy (`GAME=`, `EXE=`, `IN=@file`,
  `SAVE=`, `INI=`, `T=`; Windows paths must be absolute).
- Record input: `LARECOMP_RECORD_INPUT=<file>`. Replay:
  `LARECOMP_INPUT=@<file>`.
- `GAME=<install> tools/za/watch-log.sh` tails `logs/play.log`.
- Profiling: `LARECOMP_VK_PROF=1`, `LARECOMP_SLOW_FRAME_MS`,
  `LARECOMP_SAMPLE=<delay>,<dur>` (`LARECOMP_SAMPLE_EXEC=1` for
  command-list stacks), `LARECOMP_PROF_SVC=1`, `LARECOMP_LOG_READS=<file>`.
- Common kill switches: `LARECOMP_RENDER_THREAD=0`, `LARECOMP_VK_RECORDER=0`,
  `LARECOMP_VK_NO_SET_REUSE=1`, `LARECOMP_VK_NO_KEY_MEMO=1`,
  `LARECOMP_VK_GMEM_FAST=0`, `LARECOMP_VK_GFAST_MERGE=0`,
  `LARECOMP_VK_PAGES_OUTSIDE=0`.
- Detail for contributors is in `CLAUDE.md`, `CONTRIBUTING.md` and
  `docs/`.

## Licenses

Root `LICENSE` is MIT (RetroPCP). Upstream/standalone notices are in
`licenses/`; vendored components in `third_party/` keep their own licenses.
Never remove or rename third-party license files when packaging; release
scripts copy `licenses/` alongside `README.md` and `LICENSE`.

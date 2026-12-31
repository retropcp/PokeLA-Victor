# PokeLA-Victor: notes for Claude

A static-recompilation PC port of **Pokémon Legends: Arceus 1.1.1**, fork of
[PokeL-ARecomp](https://github.com/fabioschmidt01/PokeL-ARecomp) v0.27.2 with
selected v0.27.3 fixes, itself derived from LAS Recomp by Peiikai. Maintained
by retropcp. The game's ARM64 code is turned into C ahead of time; the runtime
re-implements the Switch OS and its GPU (NVN -> Vulkan, plus Metal on macOS).
Supported game version: **1.1.1** (base title `01001F5010DFA000`, update
`01001F5010DFA800`, `main` build ID `AEE8F150DDA1B5A8`).

Branches: `main` is official releases only; `dev-main-rel` takes fixes and
small improvements for the next release; `dev-main-exp` holds experimental
work. See `CONTRIBUTING.md`.

Machine-specific paths (game files, install folder) belong in
`CLAUDE.local.md` when present.

## Where things are

- `tools/gen.py`, `lifter.py`, `analyze.py`, `patches.py`, `simd_c.py`,
  `flagfuse.py`, `regpromote.py`, `pla_patches.py`: the generator that turns
  ARM64 into C. Players run the frozen `lasgen` helper from the start screen
  (`runtime/gamebuild.c`) to build `lasgame` from their own files.
- `runtime/main.c`: logging, startup and launcher entry.
- `runtime/kernel.c`: threads, mutexes/condvars, address arbiter, memory map,
  SVCs.
- `runtime/paths.c`: data root selection and bundled resources. Windows is
  portable (data next to `PokeLA-Victor.exe`); Linux is
  `$XDG_DATA_HOME/plarecomp` (`~/.local/share/plarecomp`); macOS uses
  `~/Library/Application Support/com.peiikai.lasrecomp`. `larecomp.ini`,
  `extracted/`, `save/`, `mods/`, `cache/`, `logs/` live there.
- `runtime/services/fs.c`: RomFS, mod layers (`mods/<name>/romfs`, including
  `arc/data.trpfd` unlisting) and saves (`save/save_0/`).
- `runtime/gamebuild.c`: first-launch game build orchestration (extraction,
  code generation, Zig compile, cache/resume handling).
- `runtime/build_cache.cpp`, `runtime/gamelib.c`: cached game library build
  and loading.
- `runtime/crash_report.c`: crash dialog, log gathering and prefilled GitHub
  bug reports. `runtime/crash_explain.c`: plain-language crash explanation.
- `runtime/nvn/rqueue.c`: render thread. `nvnQueueSubmitCommands` queues the
  call's lists and returns; the render thread translates them. Fences are
  item numbers.
- `runtime/nvn/vulkan/exec.c`: command-list translation, pipeline keys,
  descriptor/uniform handling, GMEM_FAST, vertex cache, page-write tracking.
- `runtime/nvn/vulkan/record.c`: recorder thread. Every `vkCmd*` /
  descriptor / queue call goes through a `rec_*` wrapper; never call `vkCmd*`
  directly from translation code (race with the recorder).
- `runtime/nvn/vulkan/textures.c`: texture upload/unpack (deswizzle queue and
  `LARECOMP_TEX_UNPACK_THREADS`), prefetching, changes.
- `runtime/nvn/vulkan/device.c`: Vulkan device/swapchain, present, `[mem]`,
  `[scale]`, screenshots, driver checks.
- `runtime/nvn/maxwell/translate.c`: Maxwell shader -> GLSL/MSL.
- `runtime/nvn/shader_prep.c`, `shader_seen.c`: shader variant preparation
  and cache warming.
- `runtime/ui/launcher.mm`: PokeLA-Victor's own start screen (Home, Mods,
  Saves, Settings, About; game-file setup, save import, update check, log
  saving, GitHub report button). `runtime/ui/menu.mm`: F1 settings menu.
- `runtime/hle/*`: host-side HLE hooks and HLE implementations (input, audio,
  framepace, etc.). LAS Recomp's Zelda-only features (warp, souls, digs,
  rando, cosmetics, LiveSplit, etc.) are gated off for Pokémon Arceus; keep
  them compiling and avoid breaking upstream merge paths where practical.
- `runtime/platform/*`: Windows/macOS/Linux OS layers (`platform.h`).
- `tools/za/`: Z-A/Arceus tooling and scripts (`dist.sh`, `dist-linux.sh`,
  `build-linux.sh`, `build-win.sh`, `perf-win.sh`, `watch-log.sh`,
  `xbox_attack_layout.py`, `za-default.ini`, etc.).
- `tools/zaimport/`: C#/.NET game-file importer (publishes self-contained
  single-file `zaimport`). `tools/PokeL-Extractor/`: optional standalone
  extractor. `tools/zaprompts.spec`: frozen prompt/button icon helper.

## Building

Use relative paths from the repository root. Never hard-code machine paths.

- **Windows release**: from an MSYS2 UCRT64 shell,
  `ZIP=1 bash tools/za/dist.sh` -> `build/dist-za/PokeLA-Victor/` and
  `PokeLA-Victor-windows-x64.zip`. One-time setup:
  `powershell -ExecutionPolicy Bypass -File tools\setup_windows.ps1`.
  Details in `docs/BUILD-windows.md`.
- **Windows dev exe**:
  `make -j"$(nproc)" B=build/za-dist DEPS="$PWD/build/deps-win" RELEASE=1 GENARCH=-march=x86-64-v3 GENOPT="-O1 -DGUEST_VOLATILE" build/za-dist/PokeLA-Victor.exe`.
  Copy the exe, its `.dll.a`, and needed DLLs next to each other to run (or
  use the package folder); the bare `build/za-dist/` exe has no DLLs beside
  it.
- **Linux native**: `tools/za/build-linux.sh` -> `build/linux/x86_64/za/lasrecomp`
  (`GAME=1` also builds game code from `extracted/exefs`).
- **Linux release**: `tools/za/dist-linux.sh` ->
  `build/dist/PokeLA-Victor-<version>-linux-x86_64.AppImage` and `.tar.gz`.
  See `docs/linux.md`.
- Keep PATH changes for MSYS2 in a subshell; an exported MSYS PATH breaks
  `cmd` in later commands.
- **`GAMELIB_ID`** (Makefile) hashes generator sources, `runtime/cpu.h`,
  `runtime/simd*.h`, `runtime/gamelib.h`, `runtime/hle/hle_symbols.txt` and
  the build flags. Changing any makes every player recompile the game
  (10-30 minutes). Runtime, Vulkan and UI changes don't, so prefer them.
- LF line endings everywhere (`core.autocrlf=false`, set by the setup script).

## Testing and debugging

- CI is `.github/workflows/build-all.yml`; pushes to `main`,
  `dev-main-exp`, `dev-main-rel` build and test, releases only from `main`.
  `python tools/test_release.py` and `tools/test_launcher_package.py` are
  quick checks.
- Release-stamping tests expect `# PokeLA-Victor vX.Y.Z` in `README.md`,
  version in `runtime/ui/launcher.mm` / `runtime/platform/windows.rc`, and
  `github.com/retropcp/PokeLA-Victor/releases` in `README.md`,
  `.github/RELEASE_NOTES.md` and `.github/ISSUE_TEMPLATE/bug_report.yml`.
- Test windows ignore keyboard and controller. Warn the user before starting
  one, and never kill or replace their running game.
- `tools/za/perf-win.sh`: scripted scratch run (never touches player saves,
  settings or caches). Takes `GAME=`, `EXE=`, `IN=@<recorded input>`, `SAVE=`,
  `INI=`, `T=`. Settings/data paths must be absolute Windows paths or the run
  silently uses defaults. Record input with `LARECOMP_RECORD_INPUT=<file>`;
  replay with `LARECOMP_INPUT=@<file>`.
- `GAME=<install> tools/za/watch-log.sh`: follows `logs/play.log` live.
- Profiling env vars include `LARECOMP_VK_PROF=1`, `LARECOMP_SLOW_FRAME_MS`,
  `LARECOMP_SAMPLE=<delay>,<dur>` with `LARECOMP_SAMPLE_EXEC=1`,
  `LARECOMP_PROF_SVC=1`, `LARECOMP_LOG_READS=<file>`, and
  `LARECOMP_RENDER_THREAD=0`. Symbolize stacks with `tools/za/stacks.py`.
- Windows: never `VirtualQuery` inside the guest window on a hot path; it is
  very slow (milliseconds per call on multi-GB windows).
- Kill switches: `LARECOMP_VK_GMEM_FAST=0`, `LARECOMP_VK_GFAST_MERGE=0`,
  `LARECOMP_IB_GUARD=0`, `LARECOMP_VK_CLAMP_COLOR=1`, `LARECOMP_WARP_EMU=0`,
  `LARECOMP_VK_SUBMIT_EACH=1`, `LARECOMP_VK_BATCH_DRAWS=<n>`,
  `LARECOMP_RENDER_THREAD=0`, `LARECOMP_VK_RECORDER=0`,
  `LARECOMP_VK_NO_SET_REUSE=1`, `LARECOMP_VK_NO_KEY_MEMO=1`,
  `LARECOMP_VK_NO_CBUF_LEAN=1`, `LARECOMP_VK_PAGES_OUTSIDE=0`,
  `LARECOMP_VK_NO_SLOT_MEMO=1`.
- In game: F1 opens the menu, F9 dumps the next frame's passes, F10 cycles the
  performance overlay, F11 / Alt+Enter toggles fullscreen, F12 saves a
  screenshot to `screenshots/`.
- Unit/fuzz tests live in `tools/test_*` (`test_lift.py`, `test_simd.py`,
  `test_flagfuse.py`, `test_regpromote.py`, `test_widescreen_proj.py`,
  `test_settings.py`, `test_save.py`, `test_nvn`/Vulkan tests, etc.); most
  checks still need real game runs.
- Issue numbers in comments that came from upstream (e.g. `issue #205`) are
  LAS Recomp's (github.com/peiikai/LASRecomp/issues), not this repository's;
  keep them so upstream merges stay clean.

## Rules

- Never commit or attach Nintendo files: game files, `extracted/`,
  `generated/`, fonts, textures, saves. Keep game files, keys, saves and
  caches out of commits and bug reports. (The pre-existing
  `textures/prompts/` button prompts are the legacy exception shipped by
  upstream; do not add more game-derived assets.)
- Mods from GameBanana etc. are not ours to bundle; they go in the player's
  `mods/` folder only.
- Comments follow the existing style: dense, explaining *why*, with
  parenthetical asides and the env var that changes behaviour. Match it.
- Guest threads are real host threads (around 150 in Arceus). Shared kernel
  state needs a lock (`g_klock`, or `g_mlock` for the memory map).
- Licenses: root `LICENSE` is MIT for RetroPCP only; other standalone/upstream
  notices are in `licenses/`; `third_party/` keeps its own licenses unchanged.
  When packaging, copy `licenses/` alongside `LICENSE`/`README.md`.

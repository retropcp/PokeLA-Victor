# Linux and Steam Deck

PokeLA-Victor runs on x86-64 Linux with Vulkan 1.2+ and glibc 2.35 or newer
(for the distributed AppImage/tarball). A CPU with SSE4.2 + POPCNT is required
(the game code is built for AVX2 / x86-64-v3 where available, with an x86-64-v2
fallback for older CPUs).

## Download

Releases include:

- `PokeLA-Victor-linux-x86_64.AppImage`
- `PokeLA-Victor-linux-x86_64.tar.gz` (the same AppDir with `AppRun` as the
  entry point, for launchers/portable installs)

Make the AppImage executable and run it:

```bash
chmod +x PokeLA-Victor-linux-x86_64.AppImage
./PokeLA-Victor-linux-x86_64.AppImage
```

If FUSE is unavailable (some containers or older systems), run it with
`APPIMAGE_EXTRACT_AND_RUN=1 ./PokeLA-Victor-linux-x86_64.AppImage`. For the
tarball, extract it and launch `./AppRun`.

The same game files as Windows are needed: your own legally dumped
*Pokémon Legends: Arceus* base game + **1.1.1** update, plus `prod.keys` (and
`title.keys` if needed). No game files ship with the app.

## Data, saves and logs

The data root on Linux is `$XDG_DATA_HOME/plarecomp`, or
`~/.local/share/plarecomp` if `XDG_DATA_HOME` is unset. It holds
`larecomp.ini`, `extracted/`, `save/`, `mods/`, `cache/`, `textures/` and:

- `logs/PokeLA-Victor.log` — newest run
- `logs/PokeLA-Victor-<date>.log` — up to five recent earlier runs
- `logs/play.log` / `play-anterior.log` — game session logs

`LARECOMP_DATA_ROOT` overrides the data folder for tests or scratch installs.
The game uses the standard SDL3 controller stack (including Steam Deck
controls); rumble and prompts follow the same settings as Windows. On Linux
kernel 6.7+ additional page-write tracking is available; it falls back safely
on older kernels.

## Building from source

Native x86-64 build (checked on Linux Mint 22 / Ubuntu 24.04 bases):

```bash
tools/za/build-linux.sh          # -> build/linux/x86_64/za/lasrecomp
GAME=1 tools/za/build-linux.sh   # + game library from your extracted/exefs
```

`tools/za/build-linux.sh` checks the system packages first and prints the
`apt install` command for anything missing. It needs clang, lld, cmake, ninja,
pkg-config, nasm, Python 3 with `venv`, curl, git, the X11/Wayland/audio/udev/
D-Bus development headers, and the Vulkan loader. SDL3, LGPL FFmpeg, shaderc
and Vulkan Memory Allocator are built once from pinned sources into
`build/linux/x86_64/deps` by `tools/linux/build_deps.sh`.

The release script builds the AppImage and tarball:

```bash
tools/za/dist-linux.sh
```

It also needs `patchelf`, `llvm-strip`/`readelf`, and the **.NET 8 SDK**
(`dotnet-sdk-8.0`) for the self-contained `zaimport`; set `ZAIMPORT=0` to skip
the importer for a test build. It produces
`build/dist/PokeLA-Victor-<version>-linux-x86_64.AppImage` and the matching
`.tar.gz`. The official release workflow uses the Ubuntu 22.04 container in
`tools/linux/Containerfile` so the binaries run on glibc 2.35+.

## Troubleshooting

- If the AppImage fails to start, check `logs/PokeLA-Victor.log` in the data
  folder above.
- Make sure the Vulkan loader and your GPU driver are installed and support
  Vulkan 1.2+ (recent Mesa/RADV or NVIDIA drivers).
- The crash dialog's **Report on GitHub** button gathers logs and opens a
  prefilled bug report; the About tab also opens a prefilled report.

<div align="center">

<a href="https://github.com/retropcp/PokeLA-Victor"><img src="docs/icon/icon.svg" alt="PokeLA-Victor sunset emblem" width="144" height="144"></a>

# PokeLA-Victor v1.2.0

**Pokémon Legends: Arceus for Windows and Linux**

English edition · 30 and 60 FPS modes · Vulkan graphics

<a href="https://recomplauncher.com/game/pokela-victor?view=game&game=pokela-victor"><img alt="Get it on RecompLauncher" src="https://recomplauncher.com/assets/press/launcher/badge-dark.svg" height="48"></a>

[![License: MIT](https://img.shields.io/badge/License-MIT-yellow.svg)](LICENSE) ·
[![Latest release](https://img.shields.io/github/v/release/retropcp/PokeLA-Victor?label=release)](https://github.com/retropcp/PokeLA-Victor/releases/latest) ·
[Download](https://github.com/retropcp/PokeLA-Victor/releases/latest) ·
[Report an Issue](https://github.com/retropcp/PokeLA-Victor/issues)

</div>

---

PokeLA-Victor turns your own copy of *Pokémon Legends: Arceus* into a native PC game. The first launch builds the game for your computer. After that, open the launcher to play, manage saves, change mods or adjust settings.

[retropcp](https://github.com/retropcp) independently maintains this fork of [PokeL-ARecomp](https://github.com/fabioschmidt01/PokeL-ARecomp) v0.27.2 with selected v0.27.3 fixes. The [credits](#contributions--credits) cover the projects and contributors behind the port.

> [!IMPORTANT]
> **Bring your own legally dumped game files.** PokeLA-Victor does not distribute ROMs, game binaries, textures, models, or encryption keys. For standalone setup, provide your own Nintendo Switch dump (base game `.nsp`/`.xci` + **1.1.1** update `v262144`) and `prod.keys` (plus `title.keys` if required by your `.nsp`).

---

## Improvements

- **Better Performance in Jubilife:** The renderer keeps more character animation data on supported NVIDIA cards. This reduces time spent transferring data in crowded views.
- **Working rain and snow:** The weather fixes address particles that hung in the air or stopped falling.
- **Reduced 90% stutters:** When enough memory is available, the game loads compiled code into memory before play. This can add a little startup time but reduces pauses when you first walk or turn the camera.
- **Delta-time game speed:** Movement, battle timers and effects account for frame time when switching between 30 and 60 FPS.
- **Better shader caching:** The game groups shader files together for faster startup reads. Discovering a new effect no longer invalidates the whole startup cache.
- **Upgraded performance on hard drives:** On Windows, slow reads can trigger background loading of common files and audio during shader preparation. The game also reads ahead when streaming files.
- **Frame pacing and audio:** The renderer does less work per draw. Frame generation checks previous frames before reusing them and backs off when audio starts running low.
- **RecompLauncher Support:** [Easy Setup](#with-recomplauncher) supports installing your own game files, launching directly, managing updates, configuring settings and backing up saves.
- **New launcher and settings:** The home screen shows your game version, controller, mods and most recent save. Press F1 in game for the matching settings menu. Settings now have more space around the controls.
- **AMD graphics on Linux and SteamOS**: Fixed a Vulkan memory mapping error on AMD systems using the RADV driver that could leave dialogue boxes empty or hide characters, scenery and effects.
- **Steam Deck and Steam Machine**: Automatic settings now distinguish Steam Deck LCD and OLED models from Steam Machines. Only the Deck defaults to handheld mode and Deck button prompts. You can still choose either setting manually.
- **Updates:** The launcher announces each new release once. Choose **View release** to open GitHub or **Later** to keep playing. The download link stays at the bottom.
- **More battles/move effects:** Startup now prepares more field and battle effects. You may still see a pause the first time you use an unfamiliar move.
- **Clear Audio:** A fix for the title screen and quiet scenes reduces background hiss.
- **Fixed Visual effects:** Battle callouts and area banners no longer show opaque rectangles where the background should be transparent.
- **Better full screen:** Windows is less likely to reset the display during full-screen play.
- **More options for draw distance:** Choose Low, Standard, High or Ultra in the video settings.

In one Jubilife test on a Ryzen 5 3600 and GTX 1660 SUPER, a crowded view went from about 46 to 60 FPS after the animation buffer change. This compares two buffer settings in the same build. Results depend on hardware, camera angle and location. Busy scenes can still dip below 60 FPS.

---

## Screenshots

<div align="center">

<img src="docs/s1.png" width="48%" alt="Screenshot 1">
<img src="docs/s2.png" width="48%" alt="Screenshot 2">

<img src="docs/s3.png" width="48%" alt="Screenshot 3">
<img src="docs/s4.png" width="48%" alt="Screenshot 4">

</div>

## Features

### Performance & Engine
- **30 FPS or 60 FPS**: Switch-native 30 FPS or delta-time-paced 60 FPS with optional automatic fallback to 30 FPS (*Drop to 30 fps when needed*).
- **Frame Generation (2x)**: Blends an intermediate frame between every two game frames (`30 → 60` or `60 → 120`) with **HUD Decoupling** (`hdr_snapshot`) to keep UI elements crisp.
- **VSync / Presentation Modes**: Choose **Off (Mailbox)** for tear-free low latency, **On (VSync 60 Hz / FIFO)**, or **Off (Uncapped / Immediate)**.
- **Internal Resolution Scaling**: `25%`, `50%`, `75%`, **Match display**, **Dynamic**, `720p (Switch handheld)`, `1x`, `1.5x`, `2x`, `3x`, `4x`.
- **VRAM & Multi-Core Scaling**: Dynamic GPU vertex-cache budgeting, multi-threaded ASTC/texture unpacking, and dedicated VRAM pool unlocking (including high-VRAM GPUs such as Intel Arc B580).

### Graphics, World & Post-Processing
- **Field of View (FOV)**: Adjustable 3D camera slider from `45°` to `90°` in **F1 > Video**.
- **Color Enhancement**: Built-in Vulkan tonemapping presets (*Hisui Vibrant*, *Hisui Cinematic*, plus retro filters).
- **Upscaling & Anti-Aliasing**: **Intel XeSS 3.0.2** (XMX on Intel Arc, DP4a on other GPUs), **AMD FSR 1** (EASU + RCAS sharpening), **AMD FSR 2**, **AMD FSR 3.1** (experimental temporal AA), **MetalFX** (macOS), and **SMAA**.
- **Lighting & Shadows**: Screen-space Ambient Occlusion (**XeGTAO**), Water Reflections (**SSR**), Screen-Space Indirect Lighting (**SSGI**), high-resolution sun shadows (up to `4x`), `16x` anisotropic filtering, and HDR output (`scRGB` / `HDR10`).
- **Ultrawide `21:9` / `32:9` (Experimental)** & **HD Texture Pack** (`textures/hd/`) support.

### Cheats, Mods & Saves
- **LayeredFS Mod Manager**: Drag and drop `.zip` or `romfs` mods directly onto the launcher, then set their load order or turn individual mods on and off.
- **Atmosphere Cheats (Experimental)**: Place `AEE8F150DDA1B5A8.txt` (for `1.1.1`) or an `atmosphere` folder inside `cheats/` next to `PokeLA-Victor.exe`, then toggle them in **F1 > Cheats**.
- **Save Protection**: Atomic pending-commit saves with automatic rotating backups (last 10 saves in `save/backups/`).

---

## Supported Game Version

| Game | Title ID | Supported Version | `main` Build ID |
|---|---|---|---|
| **Pokémon Legends: Arceus** | `01001F5010DFA000` | **1.1.1** (Update `v262144` / `01001F5010DFA800`) | `AEE8F150DDA1B5A8` |

---

## System Requirements

| Component | Minimum | Recommended |
|---|---|---|
| **OS** | Windows 10/11 64-bit or Linux x86-64 (`glibc 2.35+`) | Windows 11 64-bit / Modern Linux |
| **CPU** | x86-64 with AVX2 (4+ cores; AVX1 CPUs fall back automatically) | 6–8+ cores (4.0 GHz+ boost recommended for 60 FPS in Jubilife) |
| **GPU** | Vulkan 1.2+ capable GPU (4 GB VRAM) | Vulkan 1.3 GPU with 6–12 GB VRAM (NVIDIA / AMD / Intel Arc) |
| **RAM** | 8 GB RAM | 16 GB+ RAM |
| **Storage** | ~12 GB free space | SSD / NVMe (reduces asset & shader disk read latency) |

---

## Quick Start

### Standalone

1. Download the latest build from [Releases](https://github.com/retropcp/PokeLA-Victor/releases/latest) (`PokeLA-Victor-windows-x64.zip`, or the Linux `.AppImage` / `.tar.gz`).
2. Extract it into a writable folder (outside protected system directories).
3. Have your legal game dump ready: base `.nsp`/`.xci`, **1.1.1** update `.nsp`, and `prod.keys` (plus `title.keys` if needed).
4. Launch `PokeLA-Victor.exe` (or `AppRun` in the extracted Linux tarball / the Linux `.AppImage`).
5. Select your game files / keys in the launcher and let the **one-time** native AOT build complete.
6. Click **Play game**. Press **F1** (or **Esc** / **Minus+Plus**) anytime to configure Video, Controls, Audio, and Cheats.

### With RecompLauncher

Use a build that includes `recomplauncher.json`. For a development build, extract it and select **Add a build** in RecompLauncher’s developer tools. In Easy Setup, select your own **Pokémon Legends: Arceus 1.1.1** copy. Choose a .nup with the update included, an extracted folder containing exefs and romfs with the update applied, or a .xci/.nsp plus your prod.keys, title.keys and the update NSP if needed.

Let setup finish compiling, then press **Play**. RecompLauncher manages updates and keeps your settings, saves, mods and logs in `recompdata/` inside the installation. Your standalone saves stay separate. Use **Open Mods Folder** for mods or **F1** in game for additional settings.

---

## Controls & Shortcuts

| Keyboard / Mouse | Action | Gamepad |
|---|---|---|
| `W` / `A` / `S` / `D` | Move | Left Stick |
| Mouse Move | Camera | Right Stick |
| Left Click | Throw / Send Pokémon (`ZR`) | `ZR` |
| Right Click | Aim (`ZL`) | `ZL` |
| `Space` / `Shift` | Dodge / Sprint (`Y` / `B`) | `Y` / `B` |
| `F1` / `Esc` | Open / Close Settings Menu | `+` + `-` (or Home) |
| `Q` / `E` | Switch Menu Tabs | `L` / `R` |
| `F9` | Dump Next Frame Passes | — |
| `F10` | Cycle Performance Overlay | — |
| `F12` | Save Screenshot (`screenshots/`) | — |
| `F11` / `Alt+Enter` | Toggle Fullscreen | — |

---

## Updating

On Windows, close the game and extract the new ZIP over the previous folder. On Linux, replace the AppImage (or extract the new tarball over the old folder) and make the AppImage executable again. Keep your saves and settings. Back up your save folder before upgrading.

For maintainers, [publishing a build](docs/releases.md) covers repository links, version numbers and the release workflow.

## Contributions & Credits

[RetroPCP](https://github.com/retropcp/PokeLA-Victor) hosts the project. Development included AI assistance with code, debugging, testing and documentation.

PokeLA-Victor builds on work from the static recompilation and Pokémon emulation communities.

- **[zenderman2](https://github.com/zenderman2)** — Maintainer of **PokeLA-Victor**: 60 FPS delta-time & frame-counter fixes, NVN alpha-test fix, audio hiss fix, Jubilife/renderer tuning, static draw distance & FOV integration, unified `PokeLA-Victor` UI overhaul, and build optimizations.
- **[fabioschmidt01](https://github.com/fabioschmidt01/PokeL-ARecomp)** — Creator of **PokeL-ARecomp** (`v0.27.2` / `v0.27.3`), Intel XeSS / Arc / Xeon optimizations, HUD decoupling, Hisui visual filters, and ongoing upstream fixes.
- **[Peiikai](https://github.com/peiikai/LASRecomp)** — Creator of **LAS Recomp**, the foundational ARM64-to-C static recompiler, Horizon HLE kernel, memory architecture, and Maxwell-to-Vulkan backend.
- **[Hexveil404](https://github.com/Hexveil404/PokeZ-ARecomp)** — Creator of **PokeZ-ARecomp**, extending LAS Recomp to modern Pokémon titles and Switch services.
- **Key Upstream Contributors**:
  - **[didslima](https://github.com/didslima)** — Ultrawide (`21:9` / `32:9`) Hor+ camera projection & world-anchored HUD scaling.
  - **[yande111](https://github.com/yande111)** — Device-local `gfast` buffer copy architecture, transform feedback mirroring, and GPU profiling improvements.
  - **[witcliff-byte](https://github.com/witcliff-byte)** — NVN alpha-test comparison follow-ups (`#26` / `#52`).
  - All upstream contributors to **LAS Recomp**, **PokeZ-ARecomp**, and **PokeL-ARecomp** (including `huangjianqin`, `Primož Ocepek`, `Felipe Dias`, `Atterax`, and community testers).
- **Dependencies & References**: **[ZstdSharp](https://github.com/oleg-st/ZstdSharp)** (NUP decompression), **[LibHac](https://github.com/Thealexbarney/LibHac)** (Thealexbarney), **[Ryujinx](https://github.com/Ryujinx/Ryujinx)** (hardware & HLE reference), SDL3, FFmpeg, Dear ImGui, Vulkan Memory Allocator (VMA), Shaderc, XeGTAO, AMD FidelityFX, Intel XeSS, Zig, and LLVM/Clang.

---

## License

PokeLA-Victor is available under the [MIT License](LICENSE). Upstream and standalone notices, including Peiikai’s original LAS Recomp copyright notice, are in [`licenses/`](licenses/README.md).

> [!NOTE]
> The MIT License covers this project's own source code. It does not cover *Pokémon Legends: Arceus* or any Nintendo / Game Freak / The Pokémon Company intellectual property, nor third-party libraries in `third_party/`, which retain their respective licenses. This fan-made preservation and research project is not affiliated with or endorsed by Nintendo, Game Freak, Creatures Inc., or The Pokémon Company.

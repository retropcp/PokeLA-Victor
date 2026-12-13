<div align="center">

<img src="docs/icon/icon_1024.png" alt="PokeLA-Victor Icon" width="140">

# PokeLA-Victor

**Pokémon Legends: Arceus for Windows and Linux**

Native PC gameplay · 30 and 60 FPS modes · Vulkan graphics

[![License: MIT](https://img.shields.io/badge/License-MIT-yellow.svg)](LICENSE) ·
[![Latest release](https://img.shields.io/github/v/release/zenderman2/PokeLA-Victor?label=release)](https://github.com/zenderman2/PokeLA-Victor/releases/latest) ·
[Download](https://github.com/zenderman2/PokeLA-Victor/releases/latest) ·
[Report an Issue](https://github.com/zenderman2/PokeLA-Victor/issues)

</div>

---

PokeLA-Victor turns your own copy of *Pokémon Legends: Arceus* into a native PC game. The first launch builds the game for your computer. After that, open the launcher to play, manage saves, change mods or adjust settings.

This is an independent fork of [PokeL-ARecomp](https://github.com/fabioschmidt01/PokeL-ARecomp) v0.27.2 with selected v0.27.3 fixes. The [credits](#contributions--credits) cover the projects and contributors behind the port.

> [!IMPORTANT]
> **Bring your own legally dumped game files.** PokeLA-Victor does not distribute ROMs, game binaries, textures, models, or encryption keys. You must provide your own Nintendo Switch dump (base game `.nsp`/`.xci` + **1.1.1** update `v262144`) and `prod.keys` (plus `title.keys` if required by your `.nsp`).

---

## What changed since the last README

- **Jubilife Village.** The renderer keeps more character animation data on supported NVIDIA cards. This reduces time spent transferring data in crowded views.
- **Rain and snow.** The weather fixes address particles that hung in the air or stopped falling.
- **Battles and new moves.** The game prepares more known effects ahead of time. A new effect can still stutter the first time you see it.
- **Hard drives.** The game reads some files ahead of time and reuses more cached work to reduce waits on slower disks.
- **New launcher and settings.** The home screen shows your game version, controller, mods and most recent save. Press F1 in game for the matching settings menu.
- **Updates.** The launcher announces each new release once. Choose **View release** to open GitHub or **Later** to keep playing. The download link stays at the bottom.

In one Jubilife test on a Ryzen 5 3600 and GTX 1660 SUPER, a crowded view went from about 46 to 60 FPS after the animation buffer change. This compares two buffer settings in the same build. Results depend on your hardware, camera angle and location. Busy scenes can still dip below 60 FPS.

## Other improvements

- **Proper 60 FPS Pacing (Delta-Time & Frame-Counting Fixes)**: 60 FPS movement and camera paired with fixed 30 Hz steppers and delta-time scaling so Pokéball throws, Berries/Bait, battle timers, and VFX stay at true **1.0x speed**, with clean 30 ↔ 60 FPS switching.
- **Audio Hiss Elimination**: Float32 audio mix normalization removes the quiet-scene and title-screen hiss while preserving normal in-game volume range.
- **NVN Alpha-Test Emulation (`discard`)**: Fixes grey/opaque rectangular boxes (`#626262`) around Strong/Agile Style callouts, area banners, and battle/world VFX.
- **Faster & Cleaner Shader Compilation**: Normal-priority worker pool (`cores - 4`), restored scene-wait framing (`6 ms` budget), asynchronous background SPIR-V disk writes (avoiding HDD write stalls on first-time effects), and curated `shaders.list` + `shaders.seen` precompilation without bloated guessed boot compiles.
- **Fullscreen Stability**: Prevents false-positive GDI screen-watch swapchain resets (`screen_watch`) on Windows DirectFlip fullscreen while keeping `VK_KHR_present_wait` active.
- **Unified `PokeLA-Victor` F1 Settings UI**: Streamlined **Controls · Video · Audio · Cheats · Quit** tabs (merging *Video*, *Advanced Video*, *Draw Distance*, *FOV*, *Language*, and *Discord Status* under **Video**) with the Victor sunset emblem.
- **Static In-Engine Draw Distance Presets**: Safe native C presets (**Low -25%**, **Standard 1x**, **High 2.5x**, **Ultra 4x**) with key-name verification before patching `field_common_config.bin` so custom mod layouts remain untouched.
- **Upstream `v0.27.3` Reliability Cherry-Picks**: Full-path `lasgame.dll` loading + automatic Windows Error `193` `.id` recovery, `VK_KHR_robustness2` / `VK_EXT_robustness2` support (enabled by default on Linux RADV), decoded Windows NTSTATUS crash logging + single-process generator retry in `gamebuild`.

---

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
- **LayeredFS Mod Manager**: Drag and drop `.zip` or `romfs` mods directly onto the launcher, with load-order priority and one-click PT-BR translation toggle support.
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

1. Download the latest build from [Releases](https://github.com/zenderman2/PokeLA-Victor/releases/latest) (`PokeLA-Victor-windows-x64.zip` or `.AppImage`).
2. Extract it into a writable folder (outside protected system directories).
3. Have your legal game dump ready: base `.nsp`/`.xci`, **1.1.1** update `.nsp`, and `prod.keys` (plus `title.keys` if needed).
4. Launch `PokeLA-Victor.exe` (or the Linux `.AppImage`).
5. Select your game files / keys in the launcher and let the **one-time** native AOT build complete.
6. Click **Play game**. Press **F1** (or **Esc** / **Minus+Plus**) anytime to configure Video, Controls, Audio, and Cheats.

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
| `F10` | Save Screenshot (`screenshots/`) | — |
| `F11` / `Alt+Enter` | Toggle Fullscreen | — |

---

## Updating

On Windows, close the game and extract the new ZIP over the previous folder. On Linux, replace the AppImage and make it executable. Keep your saves and settings. Back up your save folder before upgrading.

For maintainers, [publishing a build](docs/releases.md) covers repository links, version numbers and the release workflow.

## Contributions & Credits

PokeLA-Victor builds directly on the work of the static-recompilation and Pokémon emulation community:

- **[zenderman2](https://github.com/zenderman2/PokeLA-Victor)** — Maintainer of **PokeLA-Victor**: 60 FPS delta-time & frame-counter fixes, NVN alpha-test fix, audio hiss fix, Jubilife/renderer tuning, static draw distance & FOV integration, unified `PokeLA-Victor` UI overhaul, and build optimizations.
- **[fabioschmidt01](https://github.com/fabioschmidt01/PokeL-ARecomp)** — Creator of **PokeL-ARecomp** (`v0.27.2` / `v0.27.3`), Intel XeSS / Arc / Xeon optimizations, HUD decoupling, Hisui visual filters, and ongoing upstream fixes.
- **[Peiikai](https://github.com/peiikai/LASRecomp)** — Creator of **LAS Recomp**, the foundational ARM64-to-C static recompiler, Horizon HLE kernel, memory architecture, and Maxwell-to-Vulkan backend.
- **[Hexveil404](https://github.com/Hexveil404/PokeZ-ARecomp)** — Creator of **PokeZ-ARecomp**, extending LAS Recomp to modern Pokémon titles and Switch services.
- **Key Upstream Contributors**:
  - **[didslima](https://github.com/didslima)** — Ultrawide (`21:9` / `32:9`) Hor+ camera projection & world-anchored HUD scaling.
  - **[yande111](https://github.com/yande111)** — Device-local `gfast` buffer copy architecture, transform feedback mirroring, and GPU profiling improvements.
  - **[witcliff-byte](https://github.com/witcliff-byte)** — NVN alpha-test comparison follow-ups (`#26` / `#52`).
  - All upstream contributors to **LAS Recomp**, **PokeZ-ARecomp**, and **PokeL-ARecomp** (including `huangjianqin`, `Primož Ocepek`, `Felipe Dias`, `Atterax`, and community testers).
- **Dependencies & References**: **[LibHac](https://github.com/Thealexbarney/LibHac)** (Thealexbarney), **[Ryujinx](https://github.com/Ryujinx/Ryujinx)** (hardware & HLE reference), SDL3, FFmpeg, Dear ImGui, Vulkan Memory Allocator (VMA), Shaderc, XeGTAO, AMD FidelityFX, Intel XeSS, Zig, and LLVM/Clang.

---

## License

This project is licensed under the **MIT License** — see the [LICENSE](LICENSE) file as-is for full terms (`Copyright (c) 2026 Peiikai`).

> [!NOTE]
> The MIT License covers this project's own source code. It does not cover *Pokémon Legends: Arceus* or any Nintendo / Game Freak / The Pokémon Company intellectual property, nor third-party libraries in `third_party/`, which retain their respective licenses. This fan-made preservation and research project is not affiliated with or endorsed by Nintendo, Game Freak, Creatures Inc., or The Pokémon Company.

# Changelog

## v1.1.3

### Fixed
- **Vulkan shader cache** — Fixed a case where loading from the title screen could reuse a shader that expected floating-point textures when the game bound integer textures. This addresses a possible cause of the driver timeout reported on the Radeon RX 7900 XTX. Confirmation on that card is still pending.
- **Vulkan rendering** — Corrected dual-source blending, supplied a default point size when a shader omits it, and disabled alpha-to-coverage for passes that output no alpha.
- **HUD rendering** — Fixed an invalid Vulkan image transition when SMAA, HDR or frame generation creates or resizes the scene image used to separate the HUD.
- **Mesh indices** — Fixed a case where the renderer could read mesh indices from a Vulkan buffer that only supported vertex data when mapping part of the game's memory.
- **NVIDIA crash diagnostics** — Fixed a timing issue that could make optional GPU tracing write a checkpoint before command recording began.

### Performance
- **Camera turns** — Reduced shader work when new scenery comes into view. The renderer now reuses prepared shaders when only unused texture slots have changed type.

## v1.1.2

### Fixed
- **Floating campfire flames** — Fixed a Vulkan buffer reuse bug that could place a flame above the cooking pot. The renderer now recognizes when the game reuses particle memory for a different effect and keeps old GPU positions out of the new effect.
- **Missing text and scenery on AMD Linux and SteamOS** — Fixed a Vulkan memory mapping error that could leave dialogue boxes empty and hide characters, scenery and effects on systems using the RADV driver.
- **Controller name entry** — Pressing Start as you select the last letter now includes that letter. Start and OK keep the dialog open if the name is empty.
- **Steam Machine detection** — Automatic handheld mode and Steam Deck button prompts now apply only to Steam Deck LCD and OLED models. Manual choices still take precedence.

### Changed
- **F9 frame dumps** — The log now includes the previous 120 frames of draw counts, skipped draws, texture uploads and shader wait times. Press F9 just after a brief rendering glitch to capture what happened leading up to it.

## v1.1.1

### Fixed
- **Terrain visual glitches** — Fixed diagonal stripes, bottom-edge ticks, and mirror-like patches on the ground caused by a depth-clamp mismatch between depth pre-passes and G-buffer passes.
- **Linux CJK & Korean fonts** — Added broader Linux distro paths, TrueType-only checks, script-glyph validation, and `fc-list` fallback so Korean (`한국어`), Simplified Chinese (`简体中文`), and Traditional Chinese (`繁體中文`) no longer fall back to `????`.
- **HDR output** — Switched highlight expansion to perceptual luminance with a smoother shoulder, higher default knee (`0.65`), peak clamping, and `VK_EXT_hdr_metadata` mastering metadata.
- **60 FPS pacing stability** — Switched `FieldMessageWindow` typewriter pacing to a per-window 30 Hz accumulator and expanded `rt_pla_30hz_step_for` to 2048 slots with LRU eviction so simultaneous windows and throwable counters don't collide.

### Performance
- **Narrowed per-frame Vulkan barriers** — Replaced full `ALL_COMMANDS` barriers in `post_pass_ex`, `post_process`, and `hdr_snapshot` with stage/access-scoped barriers so passes can overlap safely.
- **Cached `LARECOMP_FPS` env lookup** — Avoids repeated `getenv()` calls inside `rt_pla_is_60fps()`.
- **Faster first-time compilation** — Cached `giant_kind()` per file (avoids reading each `.c` file up to 4×), added largest-first (LPT) scheduling to eliminate idle tail cores, raised safe parallel jobs on 16 GB / 12-thread CPUs (7 → 10) while capping concurrent hot-giant `-O1` compiles at 2, and added `resident_bg_parts_model.gfpak` to HDD startup warm-up.

### Changed
- **Discord Rich Presence branding** — Updated `DISCORD_APP_ID` to the PokeLA-Victor application ID alongside the existing **Get PokeLA-Victor** GitHub button (`https://github.com/retropcp/PokeLA-Victor`).
- **Build timer & ETA** — Added colon to `Time: xx:xx:xx` and switched ETA to actual compiled-byte throughput with EWMA smoothing so remaining minutes stay realistic instead of staying artificially low.

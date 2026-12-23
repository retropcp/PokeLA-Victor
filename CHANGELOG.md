# Changelog

All notable user-facing changes in PokeLA-Victor v1.1.1 are listed here.

## Unreleased

### Fixed
- **Terrain visual glitches** — Fixed diagonal stripes, bottom-edge ticks, and mirror-like patches on the ground caused by a depth-clamp mismatch between depth pre-passes and G-buffer passes.
- **Linux CJK & Korean fonts** — Added broader Linux distro paths, TrueType-only checks, script-glyph validation, and `fc-list` fallback so Korean (`한국어`), Simplified Chinese (`简体中文`), and Traditional Chinese (`繁體中文`) no longer fall back to `????`.
- **HDR output** — Switched highlight expansion to perceptual luminance with a smoother shoulder, higher default knee (`0.65`), peak clamping, and `VK_EXT_hdr_metadata` mastering metadata.
- **60 FPS pacing stability** — Switched `FieldMessageWindow` typewriter pacing to a per-window 30 Hz accumulator and expanded `rt_pla_30hz_step_for` to 2048 slots with LRU eviction so simultaneous windows and throwable counters don't collide.

### Performance
- **Narrowed per-frame Vulkan barriers** — Replaced full `ALL_COMMANDS` barriers in `post_pass_ex`, `post_process`, and `hdr_snapshot` with stage/access-scoped barriers so passes can overlap safely.
- **Cached `LARECOMP_FPS` env lookup** — Avoids repeated `getenv()` calls inside `rt_pla_is_60fps()`.

### Changed
- **Discord Rich Presence branding** — Updated `DISCORD_APP_ID` to the PokeLA-Victor application ID alongside the existing **Get PokeLA-Victor** GitHub button (`https://github.com/retropcp/PokeLA-Victor`).

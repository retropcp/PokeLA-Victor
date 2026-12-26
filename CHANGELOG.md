# Changelog

All notable user-facing changes in PokeLA-Victor are listed here.

## v1.2.0

### Added — Online / Multiplayer Tab (Experimental)
> **Note:** Online Multiplayer is currently **experimental** and in early development. Discovery works over local LAN and private virtual-LAN networks (such as ZeroTier, Tailscale, Radmin VPN, or Hamachi) on UDP port `47900`. Public internet relay/hole-punching is not included yet.

- **Online Multiplayer tab** — Added an **Online** tab next to **Mods** matching the launcher's visual style, with a paged lobby browser (10 entries per page), **Create**, **Refresh**, and **Filter** controls, lobby type badges (`Casual`, `PvP`, `Trade`), lock icon for private lobbies, unique 6-character lobby ID with one-click copy (changes to a checkmark on copy), current/max player count, and quick icon actions for **Join**, **Report**, and **Block**.
- **Serverless LAN / virtual-LAN lobby networking (`runtime/net_lobby.c`)** — Hosts broadcast UDP beacons every 1.5s to `255.255.255.255` and multicast `239.255.47.90:47900`, with an ephemeral direct UDP socket for join handshakes, heartbeats, state syncing, host promotion, kick, ban, leave, and chat.
- **Security & authentication (Monocypher 4.0.2)** — Ephemeral X25519 key exchange per join handshake, random 32-byte nonce challenge-response using BLAKE2b (passwords are never sent in plaintext), pre-censored host names in private lobby beacons (first 2 letters + `....`; full name revealed only after password verification), and per-lobby XChaCha20-Poly1305 encrypted chat.
- **Active lobby view** — Opening the Online tab while in a lobby displays the lobby heading, type pill, **Edit** (host only), **Exit** (with confirmation dialog), **Report** (hidden for host), player list with **Host** and **You** tags, host-only **Make Host** (crown icon), **Kick**, and **Ban** actions (with automatic host transfer on leave and lobby deletion when empty), a separate Lobby ID box with copy feedback, and a scrollable E2EE chat card. Trainer IDs are hidden from the UI to prevent spoofing.
- **Lobby rules & progression gating** — Create/Edit modals support lobby name (5–15 chars), max players (2–5), Public/Private visibility with password, **Free for all** toggle (hidden for `Trade`), **Enforce Galaxy Star Rank** (on by default), optional **Level cap (1–100)** checking both Party and Boxes, and **Chat enabled** toggle (on by default; disables input, hides send button, and drops messages on sender/host/clients when off). Promoting a new host automatically opens the Edit modal and pauses joins until saved or canceled. Rule updates are announced in chat.
- **Requirements column & tooltips** — Shows the lobby's main mission and level cap beside the player count and in the listing table, with an info (`i`) icon tooltip expanding the mission number into its title (e.g. `Mission 5: A Request from Mai`).
- **Save eligibility gate & `PA8` integrity checks** — Online access requires a real save file with at least 1 Pokémon in the party and Galaxy Team membership (no star rank required). Reads exact trainer name, Trainer ID, main mission (`now_quest` in block `0x549B6033`), Galaxy Star Rank (`0x50FE632A`), Party (`0x2985FE5D`), and Pastures (`0x47E1CEAB`). Both client and host run `PA8` checksum and sanity checks (species `1–905`, moves `0–850` with no duplicates, and exact Gen-8 EXP bounds for all 6 growth rates across `Lv.1–100` to avoid false rejections).
- **Reporting, blocking & moderation** — Host-verified joined-only reporting (using Monocypher keyed BLAKE2b join receipts) with 5 preset reasons, deduplicated per reporter, capped at `5+` with a warning badge and hover tooltip listing report reasons (showing `"and more..."` past 5). Block hides a lobby ID from the local list. Banned players see a `"You are banned from this lobby."` alert when attempting to rejoin.
- **Chat safety & rate limits** — Enforces max 3 emojis per message, blocks links, and limits chat to `2 messages/sec` on sender, host, and receivers. Added cooldown/rate limits for Create, Refresh, Join, Leave, and Report actions.
- **Expanded Filter modal** — Filter lobbies by **Type**, **Visibility**, **Lobby ID**, **Mission** (`Any` or `M#1–M#27`, showing selected and lower sorted descending), **Galaxy Rank** (`Any` or `★0–★10`, sorted descending), and **Level cap** (`1–100`, showing capped lobbies `<=` the entered level in descending order), with an active-filter indicator dot and **Clear** button.
- **UI polish** — Animated three-pill loading wave during refresh (table headers hidden while refreshing or empty), centered empty/no-save states, chat message word-wrapping, smooth host-transfer list reordering, rounded dark modals and dropdowns, and `IMGUI_USE_WCHAR32` enabled in `third_party/imgui/imconfig.h` for Unicode/emoji support (Windows Segoe UI Emoji fallback merged into body font).

### Fixed
- **State sync on simultaneous disconnects** — Added monotonic `state_seq` and `MSG_SYNC` inside heartbeats so player lists and lobby rules stay accurate across all clients when multiple players close the app simultaneously, and guests always see the host's exact lobby rules instead of `"Free for all"`.
- **Chat visibility behind modals** — Kept the active lobby chat card visible (and dimmed) when opening modals such as **Edit** instead of hiding it.
- **`PA8` party level & EXP verification** — Fixed party tail decryption to use a fresh LCG seed (`ec`) and read `Stat_Level` at `0x168`, and replaced the heuristic EXP range (which could falsely reject legitimate Erratic and Fluctuating Pokémon) with exact integer Gen-8 per-level min/max tables.

## v1.1.2

### Fixed
- **Floating campfire flames** — Fixed a Vulkan buffer reuse bug that could place a flame above the cooking pot. The renderer now recognizes when the game reuses particle memory for a different effect and keeps old GPU positions out of the new effect.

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

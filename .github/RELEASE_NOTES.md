## New in v1.1.3

Fixed Vulkan shader cache and rendering errors found while investigating a Radeon RX 7900 XTX driver timeout after pressing A on the title screen; the fix was tested on that card and the game ran smoothly. This update also fixes HUD image transitions when SMAA, HDR or frame generation creates or resizes the HUD scene image, prevents improper mesh index reads from vertex-only buffers, and fixes optional NVIDIA crash tracing. Camera turns also perform better because the renderer now reuses prepared shaders when only unused texture slots change type. See the [v1.1.3 changelog](https://github.com/retropcp/PokeLA-Victor/blob/main/CHANGELOG.md#v113) for details.

## Downloads

- **Windows x64** — Extract `PokeLA-Victor-windows-x64.zip` into a writable folder and run `PokeLA-Victor.exe`.
- **Linux x86_64** — Make `PokeLA-Victor-linux-x86_64.AppImage` executable and run it.
- **Linux portable folder** — Extract `PokeLA-Victor-linux-x86_64.tar.gz` into its own folder and run `AppRun`.
- **SHA256SUMS.txt** lists the checksums for all three downloads.

Bring your own game files for Pokémon Legends: Arceus 1.1.1. Close the game before upgrading and keep your save folder. The launcher checks for updates on startup. See [all releases](https://github.com/retropcp/PokeLA-Victor/releases).

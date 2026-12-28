## PokeLA-Victor for Windows and Linux

The launcher and settings are in English. The port requests English from the game and preserves your existing save data. Open the [project guide](https://github.com/retropcp/PokeLA-Victor#quick-start) for setup instructions.

If you used an earlier build from another repository, download this version manually once. Future update notices point to [RetroPCP releases](https://github.com/retropcp/PokeLA-Victor/releases).

## New in v1.2.0

Added the experimental **Online / Multiplayer** tab (early development: serverless LAN / private virtual-LAN UDP lobby browser, Monocypher X25519/BLAKE2b/XChaCha20-Poly1305 encrypted chat, optional `libopus` voice chat, 1:1 in-game `Online` tab, save & `PA8` integrity checks, rules/progression gating, reporting/blocking, and expanded filters). Also includes all **v1.1.2** fixes (Vulkan campfire flame buffer reuse fix, AMD Linux/SteamOS RADV memory mapping fix, Steam Machine vs Steam Deck detection, controller name entry fix, and 120-frame F9 diagnostics). See [CHANGELOG.md](https://github.com/retropcp/PokeLA-Victor/blob/main/CHANGELOG.md#v120) for details.

## Downloads

- **Windows x64** — Extract `PokeLA-Victor-windows-x64.zip` into a writable folder and run `PokeLA-Victor.exe`.
- **Linux x86_64** — Make `PokeLA-Victor-linux-x86_64.AppImage` executable and run it.
- **Linux portable folder** — Extract `PokeLA-Victor-linux-x86_64.tar.gz` into its own folder and run `AppRun`.
- **SHA256SUMS.txt** lists the checksums for all three downloads.

Bring your own game files for Pokémon Legends: Arceus 1.1.1. Close the game before upgrading and keep your save folder. The launcher checks for updates on startup.

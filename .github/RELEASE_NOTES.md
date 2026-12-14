## PokeLA-Victor for Windows and Linux

The launcher and settings are in English. The port requests English from the game and preserves your existing save data. Open the [project guide](https://github.com/retropcp/PokeLA-Victor#quick-start) for setup instructions.

If you used an earlier build from another repository, download this version manually once. Future update notices point to [RetroPCP releases](https://github.com/retropcp/PokeLA-Victor/releases).

## New in v1.1.0

- Windows loads game code before play to reduce first-movement stutters. Slow drives can also preload common files and audio during shader preparation.
- More field and battle effects are prepared ahead of time. The startup shader cache stays valid as you encounter new effects.
- The renderer does less work per draw. Frame generation checks for invalid frames and backs off when the audio buffer runs low.
- RecompLauncher now supports Easy Setup, direct launch, settings, save backups and updates.
- Settings have more breathing room, and About now identifies retropcp as the independent maintainer.

## Downloads

- **Windows x64** — Extract `PokeLA-Victor-windows-x64.zip` into a writable folder and run `PokeLA-Victor.exe`.
- **Linux x86_64** — Make `PokeLA-Victor-linux-x86_64.AppImage` executable and run it.
- **Linux portable folder** — Extract `PokeLA-Victor-linux-x86_64.tar.gz` into its own folder and run `AppRun`.
- **SHA256SUMS.txt** lists the checksums for all three downloads.

Bring your own game files for Pokémon Legends: Arceus 1.1.1. Close the game before upgrading and keep your save folder. The launcher checks for updates on startup.

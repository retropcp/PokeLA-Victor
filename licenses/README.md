# Licenses

The root [`LICENSE`](../LICENSE) (MIT, Copyright (c) 2026 RetroPCP) covers
PokeLA-Victor's own source code. This folder keeps the other standalone
notices for the project and its upstream work:

| File | Covers | License |
| --- | --- | --- |
| [`LASRecomp-MIT.txt`](LASRecomp-MIT.txt) | [LAS Recomp](https://github.com/peiikai/LASRecomp) by Peiikai, the upstream project PokeLA-Victor is forked from | MIT |
| [`ZstdSharp-LICENSE.txt`](ZstdSharp-LICENSE.txt) | ZstdSharp (the `zaimport` game-file extractor uses it) | MIT, Copyright Oleg Stepanischev 2026 |

PokeLA-Victor is based on [PokeL-ARecomp](https://github.com/fabioschmidt01/PokeL-ARecomp)
v0.27.2 with selected v0.27.3 fixes, itself a fork of LAS Recomp.

## Third-party components

Libraries and other third-party components live under `third_party/` and keep
their own licenses there, unchanged. That includes (non-exhaustive):

- FidelityFX Super Resolution 2 and 3 (`fsr2/`, `fidelityfx-fsr3/`), under
  their AMD license files (see their `LICENSE.txt`)
- Intel XeSS (`xess/`), Intel Simplified Software License (see
  `xess/LICENSE.txt`)
- Dear ImGui (`imgui/`), MIT; its bundled examples carry their own notices
- Ryujinx code (`ryujinx/`), MIT
- SMAA (`smaa/`), under its own license file (`smaa/LICENSE.txt`)
- Ooz (`ooz/`), GPL-3.0 (see `ooz/COPYING`)
- Fonts under `third_party/fonts/`: Baloo 2 and BIZ UDPGothic (SIL Open Font
  License 1.1), DejaVu (its own license)
- `LAS-Randomizer/`, under its own license file (`LAS-Randomizer/LICENSE.txt`)
  and kept for the upstream LAS features; the Arceus game build does not use
  it

Some build helpers or optional tools are fetched/downloaded by the release
scripts at build time (e.g. Zig, ZstdSharp, .NET runtime) and are subject to
their own licenses.

## Upstream credits

The deleted upstream LAS Recomp README's credits and community-mod
acknowledgements are preserved here:

- **Community mods** whose ideas are re-implemented (no files from them are
  used): **360 Controls (And More!)** by Owen_Splat — 360-degree movement,
  blur removal (blur patch by theboy181)
  (https://gamebanana.com/mods/659802); **XBOX UI** by fellow_demo
  (https://gamebanana.com/mods/540069); **PS4 UI Buttons** by messiahgov
  (https://gamebanana.com/mods/324458); **No Hero Mode Indicator** by Boo/Calla
  (https://gamebanana.com/mods/441172).
- **LAS-Randomizer** (vendored in `third_party/LAS-Randomizer` under MIT):
  Owen_Splat, Glan, ProfessorLaw and its community. It belongs to the upstream
  LAS Recomp features, not the Arceus game build.
- **Upstream projects**: [LAS Recomp](https://github.com/peiikai/LASRecomp) by
  Peiikai and its contributors,
  [PokeL-ARecomp](https://github.com/fabioschmidt01/PokeL-ARecomp) by
  fabioschmidt01, and [PokeZ-ARecomp](https://github.com/Hexveil404/PokeZ-ARecomp)
  by Hexveil404, plus all their contributors and testers.

## Source code of bundled third-party components

Release builds may include these components (in the frozen helpers, app or
support files); their source for the shipped versions is available from:

| Component | Version | License | Source |
| --- | --- | --- | --- |
| PyInstaller (packs `lasgen`/`zaprompts`, and `rando-gen` in legacy builds) | 6.22.3 | GPL 2.0+ with bootloader exception | https://github.com/pyinstaller/pyinstaller/releases/tag/v6.22.3 |
| CPython (inside frozen helpers) | 3.12.x | PSF | https://github.com/python/cpython/releases |
| Capstone (game code generator) | 5.0.9 | BSD 3-clause | https://pypi.org/project/capstone/5.0.9/ |
| Unicorn (game code generator) | 2.1.4 | GPL 2.0 (Python bindings BSD) | https://pypi.org/project/unicorn/2.1.4/ |
| python-lz4 (includes LZ4) | 4.4.5 | BSD 3-clause; LZ4 BSD 2-clause | https://pypi.org/project/lz4/4.4.5/ |
| Zig (builds game code at setup; includes LLVM/Clang/LLD) | 0.17.0 | MIT; LLVM Apache 2.0 with LLVM exceptions | https://ziglang.org/download/0.17.0/ |
| FFmpeg (LGPL configuration) | 9.0.2 | LGPL 2.1+ | https://ffmpeg.org/releases/ |
| SDL 3 | 3.4.x | zlib | https://github.com/libsdl-org/SDL/releases |
| shaderc | 2026.x | Apache 2.0 | https://github.com/google/shaderc |
| winpthreads (Windows, mingw-w64) | 14.0.0 | MIT / BSD | https://www.mingw-w64.org/ |
| Baloo 2 SemiBold | 1.640 | SIL OFL 1.1 | https://github.com/EkType/Baloo2 |
| SMAA | 2013 | MIT | https://github.com/iryoku/smaa |
| PyPI packages in `zaprompts`: Pillow, numpy, fonttools, cffsubr, texture2ddecoder | see `tools/za/dist.sh` | their respective licenses | https://pypi.org/ |
| ooz (inside `zaprompts`) | vendored | GPL-3.0 | `third_party/ooz/` |

The scripts that fetch/build these (with checksums where available) are in
`tools/` (`build_deps_macos.sh`, `build_deps_windows.sh`,
`linux/build_deps.sh`, `za/dist.sh`, `za/dist-linux.sh`).

## Game files

None of these licenses cover *Pokémon Legends: Arceus* or any Nintendo /
Game Freak / The Pokémon Company intellectual property. PokeLA-Victor ships no
game files or game code; players supply their own legally obtained copy. This
is a fan-made preservation and research project, not affiliated with or
endorsed by Nintendo, Game Freak, Creatures Inc., or The Pokémon Company.

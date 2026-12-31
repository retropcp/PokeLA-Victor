# PokeLA-Victor releases

[retropcp/PokeLA-Victor](https://github.com/retropcp/PokeLA-Victor) is the official source for downloads, update notices and issue reports. The launcher uses the address in `runtime/project.h` even when a test build runs in another repository.

## Publishing

Push to `main` to start the [Windows and Linux workflow](../.github/workflows/build-all.yml). The workflow builds both packages, checks the ZIP and generates SHA-256 checksums. After both jobs succeed, it publishes a GitHub release for that commit in the repository running Actions. The release job needs permission to write repository contents. Pushes to `dev-main-exp` or `dev-main-rel` and manual runs produce test artifacts only. Each package includes `recomplauncher.json`. The Linux AppImage and tarball use the same AppDir.

The first release is **v1.0.0**. The workflow reads existing v1 tags from the commit history and increments the patch number for each new release. A retry of a tagged commit uses its existing version. Both jobs use the same tag. Running `python tools/stamp_release.py` prints the planned version without modifying files. Edit [the release notes](../.github/RELEASE_NOTES.md) to add information alongside GitHub's generated notes.

The Linux container produces a versioned AppImage. Actions copies it into the runner's temporary directory and compares the two files before uploading the copy. The original stays in the container's build directory.

## Update check

RecompLauncher handles updates when `RECOMPLAUNCHER=1`. The standalone launcher checks the latest public release at startup. Each new version appears once per writable data folder. Choose **View release** to open GitHub or **Later** to keep the footer link. Offline startup still works. Direct startup with `--play` skips the launcher.

Install the first official version manually if your previous build points at a different repository. Keep your save and settings folders.

For an offline test with a scratch data folder, set `LARECOMP_UPDATE_TAGS` to `v1.5.0` and open the launcher twice. Then try `v1.5.1`. The notice should appear on the first and third launches. Remove the variable afterwards. The receipt is stored in `victor-update-seen.txt`.

## App icon

Install `@resvg/resvg-js` for Node.js and run `node tools/za/make_icon.cjs` to build the desktop icon files from `docs/icon/icon.svg`.

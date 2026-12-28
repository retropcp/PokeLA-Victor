# Contributing to PokeLA-Victor

## Development branches

Development is split into two branches:

- **`dev-main-exp` (Experimental):** Contains experimental features and larger updates that may significantly change the application. These features will eventually be merged into the `main` release once they are stable and usable. Expect major changes and potentially unstable behavior.

- **`dev-main-rel` (Release):** Contains bug fixes, improvements, and direct updates intended for the next `main` release. These are generally minor to semi-major changes that can be implemented, tested, and verified relatively quickly.

Choose the appropriate branch when contributing:

- For experimental features or significant application changes, start from `dev-main-exp` and open your pull request against **`dev-main-exp`**.
- For bug fixes, smaller improvements, or release-ready updates, start from `dev-main-rel` and open your pull request against **`dev-main-rel`**.

The `main` branch is reserved for official releases. Changes from `dev-main-rel` will be merged into `main` after verification. Experimental features from `dev-main-exp` will be promoted when they are ready for release.

## Pull requests

Keep each pull request focused. Describe what changed, how to reproduce the issue (if applicable), and how you tested the fix.

For performance changes, include your hardware, settings, and before-and-after frame times from the same scene.

## Bug reports

To [report a bug](https://github.com/retropcp/PokeLA-Victor/issues/new), include:

- Operating system
- GPU
- Application version
- Steps to reproduce
- Relevant log excerpts

Remove personal paths and other private information before submitting reports.

## Important

Keep game files, keys, saves, generated code, and shader caches out of commits and bug reports.
# Publishing PokeLA-Victor

## First push

Create a public GitHub repository with `main` as its default branch. In the project root, run this once with your actual GitHub owner and repository.

```sh
python tools/stamp_release.py --configure OWNER/REPO
python tools/test_release.py
```

Commit the changed links with the project and push to the **new repository's** main branch. The command updates `runtime/project.h`, both READMEs and the issue template. It leaves Git remotes alone. The default in this checkout is `zenderman2/PokeLA-Victor`.

## Each build

[Build PokeLA-Victor](../.github/workflows/build-all.yml) stamps both packages with the repository running Actions. The built-in GitHub token needs write access to repository contents in the release job. No personal access token or external release repository is required.

A push to main builds Windows and Linux. Once both builds succeed, the workflow tests the ZIP, computes SHA-256 checksums and publishes both packages together for that commit. A manual workflow run produces test artifacts only. Edit [the release notes](../.github/RELEASE_NOTES.md) for information to include alongside GitHub's generated notes.

Run 1 produces `v1.0.1`. Run 4096 produces `v1.1.0`. Avoid renaming the workflow or resetting its run counter without adjusting the version series in `tools/stamp_release.py`. Rerunning a published run keeps the same release. A build for an older commit cannot normally replace the current main build as latest.

## Update check

The launcher checks the public GitHub latest release on startup. Each newer version gets a large notice once per writable data folder. **View release** opens GitHub. **Later** keeps the footer link available. An offline launch still works. Direct game startup with `--play` skips the launcher. An older build pointed at a different repository needs a manual download for its first switch to Victor.

For an offline test, set `LARECOMP_UPDATE_TAGS` to a newer version such as `v1.5.0` in a scratch data folder, open the launcher twice, then try `v1.5.1`. The notice should appear on the first and third launches. Remove the variable afterwards. The receipt file is `victor-update-seen.txt`.

To rebuild the checked-in icon assets from `docs/icon/icon.svg`, install `@resvg/resvg-js` for Node.js and run `node tools/za/make_icon.cjs`.

"""Smoke test the shipped program in a temporary, empty launcher installation."""
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import zipfile


def check_package(folder, archive=None):
    folder = folder.resolve()
    profile = Path("recomplauncher.json").read_bytes()
    assert (folder / "recomplauncher.json").read_bytes() == profile
    if archive:
        with zipfile.ZipFile(archive) as z:
            assert z.read("PokeLA-Victor/recomplauncher.json") == profile
    step = json.loads(profile)["prepare"]
    exe = next(folder / p for p in step["program"] if (folder / p).is_file())
    with tempfile.TemporaryDirectory() as tmp:
        data = Path(tmp) / "test data"
        data.mkdir()
        env = dict(os.environ, APPDIR=str(folder), RECOMPLAUNCHER="1", RECOMPLAUNCHER_DATA=str(data),
                   TMPDIR=tmp, TEMP=tmp, TMP=tmp)
        env.pop("APPIMAGE", None)
        # Use the launcher's exact CLI, omitting unselected inputs on a rebuild.
        args = [a for a in step["args"] if "{input:" not in a]
        # A missing game must fail cleanly, without a window or a false done marker.
        result = subprocess.run([str(exe), *args], cwd=tmp, env=env,
                                stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=45)
        assert result.returncode == 1 and b"Select your copy" in result.stdout, result.stdout
        assert (data / "larecomp.ini").exists()
        assert not (data / "extracted/recomp_state.ini").exists()
    print("Launcher package and windowless setup checks passed")


if __name__ == "__main__":
    check_package(*map(Path, sys.argv[1:]))

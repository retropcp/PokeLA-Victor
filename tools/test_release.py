"""Test release numbering and package metadata without modifying the checkout."""
from pathlib import Path
from shutil import copyfile
from tempfile import TemporaryDirectory

from stamp_release import parse, release_tag, stamp


def test_release():
    assert release_tag([], []) == "v1.0.0"
    assert release_tag(["v0.27.3", "v1.0.0-beta"], []) == "v1.0.0"
    assert release_tag(["v1.0.0"], []) == "v1.0.1"
    assert release_tag(["v1.0.9", "v1.0.10"], []) == "v1.0.11"
    assert release_tag(["v1.0.4095"], []) == "v1.1.0"
    assert release_tag(["v1.0.1"], ["v1.0.1"]) == "v1.0.1"
    for bad in ("v1.0.4096", "v1.0.00", "v1.0.1-rc", "v1...1", "../other"):
        assert parse(bad) is None
    root = Path(__file__).resolve().parents[1]
    with TemporaryDirectory() as tmp:
        out = Path(tmp)
        for name in ("README.md", "runtime/ui/launcher.mm", "runtime/platform/windows.rc"):
            (out / name).parent.mkdir(parents=True, exist_ok=True)
            copyfile(root / name, out / name)
        for tag in ("v1.0.0", "v1.0.1", "v1.1.0", "v1.1.0"):
            stamp(out, tag)
            assert f"# PokeLA-Victor {tag[1:]}" in (out / "README.md").read_text(encoding="utf-8")
            launcher = (out / "runtime/ui/launcher.mm").read_text(encoding="utf-8")
            rc = (out / "runtime/platform/windows.rc").read_text(encoding="utf-8")
            assert f'#define LARECOMP_VERSION "{tag}"' in launcher
            assert rc.count(f'"{tag[1:]}.0"') == 2
            assert "FILEVERSION " + tag[1:].replace(".", ",") + ",0" in rc
    repo = "retropcp/PokeLA-Victor"
    assert f'VICTOR_REPOSITORY "{repo}"' in (root / "runtime/project.h").read_text()
    for file in ("README.md", ".github/RELEASE_NOTES.md", ".github/ISSUE_TEMPLATE/bug_report.yml"):
        assert "github.com/" + repo + "/releases" in (root / file).read_text(encoding="utf-8")
    for script in ("dist.sh", "dist-linux.sh"):
        package = (root / "tools/za" / script).read_text(encoding="utf-8")
        assert "cp docs/icon/icon.svg" in package
        assert "README.pt-BR" not in package


if __name__ == "__main__":
    test_release()
    print("Release numbering, metadata and official links passed")

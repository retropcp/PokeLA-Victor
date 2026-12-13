"""Exercise the release stamper without changing the checkout or contacting GitHub."""
from pathlib import Path
from shutil import copyfile
from tempfile import TemporaryDirectory

from stamp_release import configure, stamp, version


def test_release():
    root = Path(__file__).resolve().parents[1]
    with TemporaryDirectory() as tmp:
        out = Path(tmp)
        for name in ("README.md", "README.pt-BR.md", ".github/ISSUE_TEMPLATE/bug_report.yml",
                     "runtime/project.h", "runtime/platform/windows.rc", "runtime/ui/launcher.mm"):
            (out / name).parent.mkdir(parents=True, exist_ok=True)
            copyfile(root / name, out / name)

        def read(path):
            return (out / path).read_text(encoding="utf-8")

        configure(out, "local/Victor")
        assert "github.com/local/Victor/issues" in read("README.md")
        assert "github.com/local/Victor/releases/latest" in read(".github/ISSUE_TEMPLATE/bug_report.yml")
        for run in [1, 4095, 4096, 4097, 4097]:
            tag = stamp(out, "fork/PC", run)
            assert f'#define LARECOMP_VERSION "{tag}"' in read("runtime/ui/launcher.mm")
            assert 'VICTOR_REPOSITORY "fork/PC"' in read("runtime/project.h")
            assert 'github.com/fork/PC/releases/latest' in read("README.pt-BR.md")
            assert read("runtime/platform/windows.rc").count(f'"{tag[1:]}.0"') == 2
            assert "FILEVERSION " + tag[1:].replace(".", ",") + ",0" in read("runtime/platform/windows.rc")
        assert version(4095) == "1.0.4095" and version(4096) == "1.1.0"
        for invalid in ("missing-owner", "a/b/c", "https://github.com/a/b", "a/.."):
            try:
                configure(out, invalid)
            except ValueError:
                continue
            raise AssertionError(invalid)


if __name__ == "__main__":
    test_release()
    print("Release metadata, fork links and version rollover passed")

"""Stamp an Actions checkout before either package is compiled."""
import argparse
import os
from pathlib import Path
import re


def version(number):
    if not 0 < number < 4096 ** 2:
        raise ValueError("Run number outside the launcher's version range")
    minor, patch = divmod(number, 4096)
    return f"1.{minor}.{patch}"


def configure(root, repository, ci=False):
    if not re.fullmatch(r"[a-zA-Z0-9-]+/[a-zA-Z0-9_.-]+", repository) or repository.split("/")[1] in (".", ".."):
        raise ValueError("Expected a GitHub owner/repository")
    header = root / "runtime/project.h"
    source = header.read_text(encoding="utf-8")
    previous = re.search(r'^#define VICTOR_REPOSITORY "([^"]+)"$', source, re.M).group(1)
    files = ["README.md", "README.pt-BR.md"]
    if not ci:
        files.append(".github/ISSUE_TEMPLATE/bug_report.yml")
    for name in files:
        p = root / name
        data = p.read_text(encoding="utf-8")
        for prefix in ("https://github.com/", "https://img.shields.io/github/v/release/"):
            data = data.replace(prefix + previous, prefix + repository)
        p.write_bytes(data.encode("utf-8"))
    header.write_bytes(source.replace(previous, repository).encode("utf-8"))


def stamp(root, repository, number):
    v = version(number)

    def replace(path, pattern, replacement, count=1):
        p = root / path
        data, n = re.subn(pattern, replacement, p.read_text(encoding="utf-8"), flags=re.M)
        if n != count:
            raise RuntimeError(f"Unexpected {path} format ({n} matches)")
        p.write_bytes(data.encode("utf-8"))

    configure(root, repository, ci=True)
    replace("runtime/ui/launcher.mm", r'^#define LARECOMP_VERSION ".*"$', f'#define LARECOMP_VERSION "v{v}"')
    replace("runtime/platform/windows.rc", r'^(FILEVERSION|PRODUCTVERSION) [0-9,]+$', r'\1 ' + v.replace(".", ",") + ",0", 2)
    replace("runtime/platform/windows.rc", r'(VALUE "(?:File|Product)Version", )"[\d.]+"', r'\1"' + v + '.0"', 2)
    return "v" + v


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--configure", metavar="OWNER/REPO", help="Update the local repository and public links")
    args = parser.parse_args()
    root = Path(__file__).resolve().parents[1]
    if args.configure:
        configure(root, args.configure)
    else:
        print(stamp(root, os.environ["GITHUB_REPOSITORY"], int(os.environ["GITHUB_RUN_NUMBER"])))

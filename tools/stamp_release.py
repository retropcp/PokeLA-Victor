"""Choose one release tag for both packages. Keep the official update URL on all builds."""
from pathlib import Path
import argparse
import re
import subprocess


def parse(tag):
    match = re.fullmatch(r"v1\.(0|[1-9]\d*)\.(0|[1-9]\d*)", tag, re.ASCII)
    if match:
        minor, patch = map(int, match.groups())
        if minor < 4096 and patch < 4096:
            return minor, patch
    return None


def release_tag(tags, current):
    """Reuse a tag on this commit, otherwise increment the newest reachable Victor tag."""
    def latest(values):
        return max((pair for tag in values if (pair := parse(tag)) is not None), default=None)

    pair = latest(current)
    if pair is None:
        minor, patch = latest(tags) or (0, -1)
        pair = divmod(minor * 4096 + patch + 1, 4096)
        if pair[0] >= 4096:
            raise ValueError("Version range exhausted")
    return f"v1.{pair[0]}.{pair[1]}"


def stamp(root, tag):
    if parse(tag) is None:
        raise ValueError("Invalid release version")
    v = tag[1:]

    def replace(path, pattern, replacement, count=1):
        p = root / path
        data, n = re.subn(pattern, replacement, p.read_text(encoding="utf-8"), flags=re.M)
        if n != count:
            raise RuntimeError(f"Unexpected {path} format ({n} matches)")
        p.write_bytes(data.encode("utf-8"))

    replace("README.md", r'^# PokeLA-Victor v?[0-9.]+$', f'# PokeLA-Victor {v}')
    replace("runtime/ui/launcher.mm", r'^#define LARECOMP_VERSION ".*"$', f'#define LARECOMP_VERSION "{tag}"')
    replace("runtime/platform/windows.rc", r'^(FILEVERSION|PRODUCTVERSION) [0-9,]+$', r'\1 ' + v.replace(".", ",") + ",0", 2)
    replace("runtime/platform/windows.rc", r'(VALUE "(?:File|Product)Version", )"[\d.]+"', r'\1"' + v + '.0"', 2)


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--tag", help="Stamp a build with the tag chosen by the version job")
    args = parser.parse_args()
    root = Path(__file__).resolve().parents[1]
    if args.tag:
        stamp(root, args.tag)
    else:
        def tags(selector):
            return subprocess.check_output(
                ["git", "tag", selector, "HEAD", "--list", "v1.*"], cwd=root, text=True
            ).splitlines()

        print(release_tag(tags("--merged"), tags("--points-at")))

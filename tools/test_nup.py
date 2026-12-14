"""Build synthetic NUPs with no game content. Run after dotnet build tools/zaimport."""
import hashlib
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

def fixture(name=b"main", compressed=False):
    # Two packages, each with an ExeFS. The update must win for the same path.
    names = b"exefs" + name
    base = 48 + 2 * 64
    files = base + 4 * 24
    children = files + 2 * 80
    toc = bytearray(children + 16) + names
    pack = struct.pack_into
    pack("<4sIQQQQ", toc, 0, b"TOC\x01", 2, 4, 2, children + 16, len(names))
    blobs = (128 + len(toc) + 15) & ~15
    payload = bytearray()
    for i in range(2):
        pack("<QIIIIB", toc, 48 + i*64, 0x01001F5010DFA000 + i*0x800, 2*i, 2*i+1, 0xffffffff, i, i)
        pack("<4I", toc, base + i*48, 0, 0, 2*i, 1)
        pack("<4I", toc, base + i*48+24, 0, 5, 2*i+1, 1)
        pack("<II", toc, children + 8*i, 2*i+1, 4+i)
        data = [b"base", b"updated"][i]
        stored = data
        if compressed:
            import zstandard
            stored = zstandard.ZstdCompressor().compress(data)
        payload.extend(bytes(-len(payload) % 16))
        pack("<IIQQQ32sB", toc, files + 80*i, 5, len(name), len(data), blobs+len(payload),
             len(stored), hashlib.sha256(data).digest(), compressed)
        payload.extend(stored)
    header = bytearray(128)
    pack("<4sHHQQ32sQQI", header, 0, b"NUP\x01", 128, 1, 128, len(toc),
         hashlib.sha256(toc).digest(), blobs, blobs+len(payload), 2)
    return header + toc + bytes(blobs-128-len(toc)) + payload

def check_import(executable):
    def check(data, good):
        with tempfile.TemporaryDirectory() as tmp:
            src, dst = Path(tmp)/"test game.nup", Path(tmp)/"output"
            src.write_bytes(data)
            run = subprocess.run([*executable, "--nup", dst, src], capture_output=True)
            assert (run.returncode == 0) == good, (run.stdout, run.stderr)
            if good:
                assert (dst/"exefs/main").read_bytes() == b"updated"
            else:
                assert b"error:" in run.stdout
            assert not (Path(tmp)/"escape").exists()

    for compressed in (False, True):
        data = fixture(compressed=compressed)
        check(data, True)
        data[-1] ^= 1
        check(data, False)
    data = fixture()
    data[200] ^= 1
    check(data, False)
    check(fixture(b"../../escape"), False)
    check(fixture()[:-1], False)
    print("NUP import, update overlay, raw/Zstd integrity, truncation and path checks passed")

if __name__ == "__main__":
    check_import(sys.argv[1:] or ["dotnet", "tools/zaimport/bin/Debug/net8.0/zaimport.dll"])

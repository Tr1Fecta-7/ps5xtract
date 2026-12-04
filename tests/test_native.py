#!/usr/bin/env python3
"""End-to-end test of the payload, built for macOS/Linux (make native).

Builds a .7z the way multi-threaded 7-Zip does (an LZMA2 stream made of
independent blocks), reads its header with ps5xtract.py, runs ps5xtract-native
on it, stops it halfway, resumes it and checks the output byte for byte.

  make native && python3 tests/test_native.py
"""
import importlib.util
import lzma
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import time
import zlib

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
NATIVE = os.path.join(ROOT, "ps5xtract-native")

spec = importlib.util.spec_from_file_location("ps5xtract", os.path.join(ROOT, "ps5xtract.py"))
px = importlib.util.module_from_spec(spec)
spec.loader.exec_module(px)


def num(v):
    """7z's variable-length number."""
    for i in range(8):
        if v < 1 << (7 * (i + 1)):
            return bytes([((0xFF << (8 - i)) & 0xFF) | (v >> (8 * i))]) + (
                v & ((1 << (8 * i)) - 1)).to_bytes(i, "little")
    return b"\xff" + v.to_bytes(8, "little")


def make_7z(path, name, blocks, dict_prop=24):
    """Writes a single-file .7z whose LZMA2 stream has one block per item of `blocks`."""
    dict_size = (2 | (dict_prop & 1)) << (dict_prop // 2 + 11)
    filt = [{"id": lzma.FILTER_LZMA2, "dict_size": dict_size}]
    # Each raw LZMA2 stream starts with a dictionary reset; drop all but the last end marker.
    packed = b"".join(lzma.compress(b, format=lzma.FORMAT_RAW, filters=filt)[:-1] for b in blocks) + b"\0"
    raw = b"".join(blocks)
    crc = zlib.crc32(raw)
    names = name.encode("utf-16-le") + b"\0\0"
    header = (
        b"\x01\x04"
        + b"\x06" + num(0) + num(1) + b"\x09" + num(len(packed)) + b"\x00"
        + b"\x07\x0b" + num(1) + b"\x00" + num(1) + b"\x21\x21" + num(1) + bytes([dict_prop])
        + b"\x0c" + num(len(raw)) + b"\x00"
        + b"\x08\x0a\x01" + struct.pack("<I", crc) + b"\x00"
        + b"\x00"
        + b"\x05" + num(1) + b"\x11" + num(len(names) + 1) + b"\x00" + names + b"\x00"
        + b"\x00"
    )
    tail = struct.pack("<QQI", len(packed), len(header), zlib.crc32(header))
    with open(path, "wb") as f:
        f.write(px.SIG + b"\x00\x04" + struct.pack("<I", zlib.crc32(tail)) + tail + packed + header)
    return raw


class Local(px.PS5):
    """read_7z on a local file instead of over FTP."""

    def __init__(self):
        pass

    def size(self, p):
        return os.path.getsize(p) if os.path.exists(p) else None

    def read(self, p, off, n):
        with open(p, "rb") as f:
            f.seek(off)
            return f.read(n)


def status(base):
    with open(os.path.join(base, "status.txt")) as f:
        return dict(line.rstrip("\n").split("=", 1) for line in f if "=" in line)


def run(base, delay_ms=0):
    env = dict(os.environ, PS5XTRACT_DELAY_MS=str(delay_ms))
    return subprocess.Popen([NATIVE, base], env=env, stdout=subprocess.DEVNULL)


def main():
    if not os.path.exists(NATIVE):
        sys.exit("build it first: make native")
    tmp = tempfile.mkdtemp(prefix="ps5xtract-test-")
    try:
        base, archive = os.path.join(tmp, "base"), os.path.join(tmp, "game.7z")
        os.makedirs(base)
        # 24 blocks: random (stored by LZMA2), compressible, and mixed.
        blocks = []
        for i in range(24):
            kind = i % 3
            if kind == 0:
                blocks.append(os.urandom(4 << 20))
            elif kind == 1:
                blocks.append((b"block %d " % i) * ((4 << 20) // 9))
            else:
                blocks.append(os.urandom(2 << 20) + bytes(3 << 20))
        raw = make_7z(archive, "folder/game.exfat", blocks)

        job = px.read_7z(Local(), archive)
        assert job["name"] == "folder/game.exfat", job
        assert job["unpacked"] == len(raw) and job["crc"] == f"{zlib.crc32(raw):08x}", job
        out = os.path.join(tmp, "game.exfat")
        with open(os.path.join(base, "job.txt"), "w") as f:
            for k, v in dict(mode="extract", archive=archive, out=out, offset=job["offset"],
                             packed=job["packed"], unpacked=job["unpacked"], prop=job["prop"],
                             crc=job["crc"], threads=3).items():
                f.write(f"{k}={v}\n")

        # Stop halfway...
        p = run(base, delay_ms=400)
        time.sleep(0.5)
        open(os.path.join(base, "stop"), "w").close()
        p.wait(timeout=30)
        st = status(base)
        assert st["state"] == "stopped", st
        with open(out + ".ps5xtract-progress") as f:
            finished = len(f.readlines()) - 1
        assert 0 < finished < len(blocks), finished
        assert not os.path.exists(out)

        # ...then resume.
        p = run(base)
        assert p.wait(timeout=60) == 0
        st = status(base)
        assert st["state"] == "done", st
        assert "CRC OK" in st["msg"], st
        with open(out, "rb") as f:
            assert f.read() == raw, "output differs"
        assert not os.path.exists(out + ".ps5xtract-part")
        assert not os.path.exists(out + ".ps5xtract-progress")

        # A wrong CRC is caught and the output is kept under its temporary name.
        os.remove(out)
        with open(os.path.join(base, "job.txt"), "a") as f:
            f.write("crc=deadbeef\n")
        p = run(base)
        assert p.wait(timeout=60) == 1
        st = status(base)
        assert st["state"] == "failed" and "CRC mismatch" in st["msg"], st
        assert os.path.exists(out + ".ps5xtract-part") and not os.path.exists(out)

        print(f"ok: {len(blocks)} blocks, stopped after {finished}, resumed, output identical, "
              "bad CRC caught")
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    main()

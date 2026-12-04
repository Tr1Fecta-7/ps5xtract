#!/usr/bin/env python3
"""ps5xtract: unpack big .7z archives on a jailbroken PS5, on several cores.

  python3 ps5xtract.py --ps5 IP extract /data/homebrew/game.7z
  python3 ps5xtract.py --ps5 IP bench   /data/homebrew/game.7z
  python3 ps5xtract.py --ps5 IP watch | stop | log

Needs ftpsrv (FTP on port 2121) and an ELF loader (port 9021) on the PS5,
and ps5xtract.elf next to this script. Nothing to install on the computer.
"""
import argparse
import ftplib
import io
import lzma
import os
import socket
import struct
import sys
import time

VERSION = "1.0.0"
BASE = "/data/ps5xtract"
HERE = os.path.dirname(os.path.abspath(__file__))
ELF = os.path.join(HERE, "ps5xtract.elf")
FINAL = ("done", "failed", "stopped", "bench_done")


class Fail(Exception):
    pass


# ----------------------------------------------------------------- FTP --


class PS5:
    def __init__(self, host, ftp_port, loader_port):
        self.host, self.ftp_port, self.loader_port = host, ftp_port, loader_port

    def ftp(self):
        f = ftplib.FTP()
        try:
            f.connect(self.host, self.ftp_port, timeout=15)
        except OSError as e:
            raise Fail(f"can't reach ftpsrv at {self.host}:{self.ftp_port} ({e}). "
                       "Is the PS5 on and ftpsrv running?")
        f.login()
        f.voidcmd("TYPE I")
        return f

    def size(self, path):
        f = self.ftp()
        try:
            d, n = path.rsplit("/", 1)
            f.cwd(d or "/")  # ftpsrv's MLSD lists the current directory
            for name, facts in f.mlsd():
                if name == n:
                    return int(facts["size"])
            return None
        except ftplib.error_perm:
            return None
        finally:
            f.close()

    def read(self, path, offset, n):
        f = self.ftp()
        try:
            s = f.transfercmd("RETR " + path, rest=offset)
            buf = bytearray()
            while len(buf) < n:
                chunk = s.recv(min(1 << 20, n - len(buf)))
                if not chunk:
                    break
                buf += chunk
            s.close()
        finally:
            try:
                f.close()
            except (ftplib.all_errors, OSError):
                pass
        if len(buf) < n:
            raise Fail(f"short read from {path}")
        return bytes(buf)

    def get_text(self, path):
        try:
            f = self.ftp()
        except Fail:
            return None
        try:
            buf = io.BytesIO()
            f.retrbinary("RETR " + path, buf.write)
            return buf.getvalue().decode(errors="replace")
        except ftplib.all_errors:
            return None
        finally:
            f.close()

    def put_text(self, f, path, text):
        f.storbinary("STOR " + path, io.BytesIO(text.encode()))

    def delete(self, f, path):
        try:
            f.sendcmd("DELE " + path)  # ftpsrv answers 226, which ftplib's delete() rejects
        except ftplib.error_perm:
            pass

    def exists(self, path):
        return self.size(path) is not None

    def send_elf(self):
        if not os.path.exists(ELF):
            raise Fail(f"{ELF} not found; keep ps5xtract.elf next to ps5xtract.py")
        with open(ELF, "rb") as fh:
            data = fh.read()
        try:
            with socket.create_connection((self.host, self.loader_port), timeout=10) as s:
                s.sendall(data)
        except OSError as e:
            raise Fail(f"can't reach the ELF loader at {self.host}:{self.loader_port} ({e}). "
                       "Run the jailbreak first.")

    def status(self):
        s = self.get_text(BASE + "/status.txt")
        if s is None:
            return None
        return dict(line.split("=", 1) for line in s.splitlines() if "=" in line)

    def running(self):
        s = self.status()
        if not s or s.get("state") in FINAL:
            return False
        try:
            return time.time() - int(s.get("beat", 0)) < 15
        except ValueError:
            return False


# ---------------------------------------------------------- 7z header --
# Just enough of the 7z format to find the packed stream of a single-file
# archive: where it starts, its sizes, its coder and the file's CRC.

SIG = b"7z\xbc\xaf\x27\x1c"
K_END, K_HEADER, K_PROPS, K_MAIN, K_FILES = 0x00, 0x01, 0x02, 0x04, 0x05
K_PACK, K_UNPACK, K_SUBSTREAMS, K_SIZE, K_CRC = 0x06, 0x07, 0x08, 0x09, 0x0A
K_FOLDER, K_UNPACK_SIZE, K_NUM_STREAMS = 0x0B, 0x0C, 0x0D
K_EMPTY_STREAM, K_NAME, K_ENCODED = 0x0E, 0x11, 0x17
LZMA2, LZMA, COPY = b"\x21", b"\x03\x01\x01", b"\x00"


class Reader:
    def __init__(self, data):
        self.d, self.p = data, 0

    def byte(self):
        if self.p >= len(self.d):
            raise Fail("7z header is truncated")
        b = self.d[self.p]
        self.p += 1
        return b

    def bytes(self, n):
        if self.p + n > len(self.d):
            raise Fail("7z header is truncated")
        b = self.d[self.p:self.p + n]
        self.p += n
        return b

    def num(self):
        first = self.byte()
        mask, value = 0x80, 0
        for i in range(8):
            if not first & mask:
                return value | ((first & (mask - 1)) << (8 * i))
            value |= self.byte() << (8 * i)
            mask >>= 1
        return value

    def bits(self, n):
        out, b, mask = [], 0, 0
        for _ in range(n):
            if not mask:
                b, mask = self.byte(), 0x80
            out.append(bool(b & mask))
            mask >>= 1
        return out

    def digests(self, n):
        defined = [True] * n if self.byte() else self.bits(n)
        return [struct.unpack("<I", self.bytes(4))[0] if d else None for d in defined]


def read_folder(r):
    coders, n_in, n_out = [], 0, 0
    for _ in range(r.num()):
        flags = r.byte()
        method = r.bytes(flags & 0x0F)
        ins, outs = (r.num(), r.num()) if flags & 0x10 else (1, 1)
        props = r.bytes(r.num()) if flags & 0x20 else b""
        coders.append({"method": method, "props": props, "in": ins, "out": outs})
        n_in, n_out = n_in + ins, n_out + outs
    for _ in range(n_out - 1):  # bind pairs
        r.num(), r.num()
    n_packed = n_in - (n_out - 1)
    if n_packed > 1:
        for _ in range(n_packed):
            r.num()
    return {"coders": coders, "n_out": n_out, "sizes": [], "crc": None}


def read_streams(r):
    info = {"pack_pos": 0, "pack_sizes": [], "folders": [], "sub_counts": None,
            "sub_sizes": None, "sub_crcs": None}
    while True:
        t = r.byte()
        if t == K_END:
            return info
        if t == K_PACK:
            info["pack_pos"] = r.num()
            n = r.num()
            while True:
                k = r.byte()
                if k == K_END:
                    break
                if k == K_SIZE:
                    info["pack_sizes"] = [r.num() for _ in range(n)]
                elif k == K_CRC:
                    r.digests(n)
                else:
                    raise Fail(f"unexpected 7z property {k:#x} in pack info")
        elif t == K_UNPACK:
            if r.byte() != K_FOLDER:
                raise Fail("unexpected 7z unpack info")
            n = r.num()
            if r.byte():
                raise Fail("7z archives with external folders aren't supported")
            folders = [read_folder(r) for _ in range(n)]
            if r.byte() != K_UNPACK_SIZE:
                raise Fail("unexpected 7z unpack info")
            for fo in folders:
                fo["sizes"] = [r.num() for _ in range(fo["n_out"])]
            while True:
                k = r.byte()
                if k == K_END:
                    break
                if k == K_CRC:
                    for fo, c in zip(folders, r.digests(n)):
                        fo["crc"] = c
                else:
                    raise Fail(f"unexpected 7z property {k:#x} in unpack info")
            info["folders"] = folders
        elif t == K_SUBSTREAMS:
            folders = info["folders"]
            counts = [1] * len(folders)
            k = r.byte()
            if k == K_NUM_STREAMS:
                counts = [r.num() for _ in folders]
                k = r.byte()
            sizes = []
            for fo, c in zip(folders, counts):
                if not c:
                    continue
                total, part = fo["sizes"][-1], []
                if k == K_SIZE:
                    part = [r.num() for _ in range(c - 1)]
                part.append(total - sum(part))
                sizes += part
            if k == K_SIZE:
                k = r.byte()
            crcs = None
            if k == K_CRC:
                need = sum(c for fo, c in zip(folders, counts) if not (c == 1 and fo["crc"] is not None))
                got = iter(r.digests(need))
                crcs = []
                for fo, c in zip(folders, counts):
                    if c == 1 and fo["crc"] is not None:
                        crcs.append(fo["crc"])
                    else:
                        crcs += [next(got) for _ in range(c)]
                k = r.byte()
            if k != K_END:
                raise Fail("unexpected 7z substreams info")
            info.update(sub_counts=counts, sub_sizes=sizes, sub_crcs=crcs)
        else:
            raise Fail(f"unexpected 7z property {t:#x}")


def read_files(r):
    n = r.num()
    names, empty = [None] * n, [False] * n
    while True:
        t = r.byte()
        if t == K_END:
            break
        size = r.num()
        data = Reader(r.bytes(size))
        if t == K_NAME:
            if data.byte():
                raise Fail("7z archives with external names aren't supported")
            raw = data.d[data.p:].decode("utf-16-le")
            names = raw.split("\0")[:n]
        elif t == K_EMPTY_STREAM:
            empty = data.bits(n)
    return [{"name": nm, "empty": e} for nm, e in zip(names, empty)]


def decode_header(ps5, path, info):
    """Unpacks an encoded (compressed) 7z header."""
    if len(info["folders"]) != 1 or len(info["folders"][0]["coders"]) != 1:
        raise Fail("this archive's header is packed in a way ps5xtract doesn't know")
    fo = info["folders"][0]
    c = fo["coders"][0]
    packed = ps5.read(path, 32 + info["pack_pos"], info["pack_sizes"][0])
    size = fo["sizes"][-1]
    if c["method"] == COPY:
        return packed[:size]
    if c["method"] == LZMA:
        d, dic = c["props"][0], struct.unpack("<I", c["props"][1:5])[0]
        filt = {"id": lzma.FILTER_LZMA1, "dict_size": dic, "lc": d % 9, "lp": d // 9 % 5, "pb": d // 45}
    elif c["method"] == LZMA2:
        p = c["props"][0]
        filt = {"id": lzma.FILTER_LZMA2, "dict_size": (2 | (p & 1)) << (p // 2 + 11)}
    else:
        raise Fail(f"the header uses coder {c['method'].hex()}, which ps5xtract doesn't know")
    out = lzma.LZMADecompressor(lzma.FORMAT_RAW, filters=[filt]).decompress(packed, size)
    if len(out) < size:
        raise Fail("couldn't unpack the 7z header")
    return out


def read_7z(ps5, path):
    """Returns the job for a single-file LZMA2 archive on the PS5."""
    total = ps5.size(path)
    if total is None:
        raise Fail(f"{path} not found on the PS5")
    head = ps5.read(path, 0, 32)
    if head[:6] != SIG:
        raise Fail(f"{path} is not a .7z archive")
    next_off, next_size = struct.unpack("<QQ", head[12:28])
    if 32 + next_off + next_size > total:
        raise Fail(f"{path} is incomplete (still downloading?)")
    data = ps5.read(path, 32 + next_off, next_size)
    for _ in range(4):
        r = Reader(data)
        t = r.byte()
        if t == K_HEADER:
            break
        if t != K_ENCODED:
            raise Fail("unexpected 7z header")
        data = decode_header(ps5, path, read_streams(r))
    else:
        raise Fail("unexpected 7z header")

    main, files = None, []
    while True:
        t = r.byte()
        if t == K_END:
            break
        if t == K_PROPS:
            while r.byte():
                r.bytes(r.num())
        elif t == K_MAIN:
            main = read_streams(r)
        elif t == K_FILES:
            files = read_files(r)
        else:
            raise Fail(f"unexpected 7z property {t:#x}")

    with_data = [f for f in files if not f["empty"]]
    if not main or not main["folders"] or not with_data:
        raise Fail("the archive is empty")
    if len(with_data) > 1 or len(main["folders"]) > 1:
        names = ", ".join(f["name"] for f in with_data[:5])
        raise Fail(f"the archive holds {len(with_data)} files ({names}...). ps5xtract only handles "
                   "archives with one file inside, like a single .exfat or .ffpfs image.")
    fo = main["folders"][0]
    methods = [c["method"] for c in fo["coders"]]
    if methods != [LZMA2]:
        raise Fail("the archive isn't plain LZMA2 (coders: %s). ps5xtract only handles 7z's "
                   "default LZMA2 compression without filters." % ", ".join(m.hex() for m in methods))
    crc = (main["sub_crcs"] or [None])[0]
    if crc is None:
        crc = fo["crc"]
    return {
        "name": with_data[0]["name"],
        "offset": 32 + main["pack_pos"],
        "packed": main["pack_sizes"][0],
        "unpacked": fo["sizes"][-1],
        "prop": fo["coders"][0]["props"][0],
        "crc": None if crc is None else f"{crc:08x}",
    }


# ----------------------------------------------------------------- CLI --


def human(n):
    n = float(n)
    for u in ("B", "KB", "MB", "GB", "TB"):
        if n < 1024 or u == "TB":
            return f"{n:.0f} {u}" if u == "B" else f"{n:.1f} {u}"
        n /= 1024


def hms(sec):
    sec = int(sec)
    return f"{sec // 3600}h{sec % 3600 // 60:02d}m"


def start(ps5, a, mode):
    if ps5.running():
        raise Fail("ps5xtract is already running on the PS5. Use `watch` to follow it or `stop`.")
    archive = a.archive if a.archive.startswith("/") else "/" + a.archive
    info = read_7z(ps5, archive)
    out = a.out or archive.rsplit("/", 1)[0] + "/" + info["name"].replace("\\", "/").rsplit("/", 1)[-1]
    if mode == "extract" and ps5.exists(out):
        raise Fail(f"{out} already exists on the PS5")
    resuming = mode == "extract" and ps5.exists(out + ".ps5xtract-progress")
    print(f"{archive}: {human(info['packed'])} packed, {human(info['unpacked'])} unpacked")
    if mode == "extract":
        print(f"  -> {out}" + ("  (resuming)" if resuming else ""))
    job = {"mode": mode, "archive": archive, "out": out, "offset": info["offset"],
           "packed": info["packed"], "unpacked": info["unpacked"], "prop": info["prop"],
           "crc": info["crc"], "threads": a.threads}
    if mode == "bench":
        job.update(bench_threads=a.bench_threads, bench_blocks=a.blocks, bench_skip=a.skip,
                   write_mb=a.write_mb)
    f = ps5.ftp()
    try:
        try:
            f.mkd(BASE)
        except ftplib.error_perm:
            pass
        for name in ("status.txt", "stop", "log.txt"):
            ps5.delete(f, f"{BASE}/{name}")
        ps5.put_text(f, BASE + "/job.txt", "".join(f"{k}={v}\n" for k, v in job.items() if v is not None))
    finally:
        f.quit()
    ps5.send_elf()
    for _ in range(20):
        time.sleep(1)
        if ps5.status():
            break
    else:
        raise Fail("ps5xtract didn't start on the PS5. Check that the ELF loader is running.")
    print("started on the PS5 (it keeps going if you close this)")
    watch(ps5)


def watch(ps5):
    last, seen = None, time.time()
    try:
        while True:
            s = ps5.status()
            if s and s.get("state") != "starting":
                seen = time.time()
                st = s.get("state", "?")
                done, total = int(s.get("done", 0)), max(1, int(s.get("total", 0)))
                speed = float(s.get("speed", 0))
                line = f"\r{st:10} {done * 100 / total:5.1f}%  {human(done)} / {human(total)}  {human(speed)}/s"
                if st == "extracting" and speed > 0:
                    line += f"  ETA {hms((total - done) / speed)}"
                elif st == "bench":
                    line += f"  {s.get('msg', '')[:40]}"
                if line != last:
                    sys.stdout.write(line.ljust(len(last or "")) if last else line)
                    sys.stdout.flush()
                    last = line
                if st in FINAL:
                    print()
                    if st == "bench_done":
                        print_bench(s.get("msg", ""))
                    else:
                        print(s.get("msg", ""))
                    return 1 if st == "failed" else 0
                try:
                    if time.time() - int(s.get("beat", 0)) > 30:
                        print("\nps5xtract stopped answering (PS5 off, in rest mode or crashed?). "
                              "Run extract again to resume.")
                        return 1
                except ValueError:
                    pass
            elif not s and time.time() - seen > 30:
                print("\nno status from the PS5")
                return 1
            time.sleep(2)
    except KeyboardInterrupt:
        print("\nstopped watching; ps5xtract keeps running on the PS5 (`watch` to look again)")
        return 0


def print_bench(msg):
    for part in msg.split(","):
        k, _, v = part.partition(":")
        if k == "write":
            print(f"  disk write:            {human(float(v))}/s")
        elif k:
            print(f"  decode, {int(k):2} thread(s):  {human(float(v))}/s")


def main():
    p = argparse.ArgumentParser(
        prog="ps5xtract", description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--ps5", required=True, metavar="IP", help="the PS5's IP address")
    p.add_argument("--ftp-port", type=int, default=2121)
    p.add_argument("--loader-port", type=int, default=9021)
    p.add_argument("--version", action="version", version=f"ps5xtract {VERSION}")
    sub = p.add_subparsers(dest="cmd", required=True, metavar="command")

    x = sub.add_parser("extract", help="unpack an archive on the PS5 (resumes if stopped)")
    x.add_argument("archive", help="path of the .7z on the PS5, e.g. /data/homebrew/game.7z")
    x.add_argument("--out", help="output path on the PS5 (default: next to the archive)")
    x.add_argument("--threads", type=int, default=3, help="decoding threads (default 3)")

    b = sub.add_parser("bench", help="measure decode speed per thread count, without writing")
    b.add_argument("archive")
    b.add_argument("--bench-threads", default="1,2,3,4", metavar="LIST", help="default 1,2,3,4")
    b.add_argument("--blocks", type=int, default=8, help="blocks decoded per round (default 8)")
    b.add_argument("--skip", type=int, default=4, help="blocks skipped first (default 4)")
    b.add_argument("--write-mb", type=int, default=2048, help="disk write test size, 0 to skip")

    sub.add_parser("watch", help="show progress")
    sub.add_parser("stop", help="stop; `extract` again resumes")
    sub.add_parser("log", help="show the log on the PS5")
    a = p.parse_args()
    if a.cmd == "bench":
        a.out, a.threads = None, 3

    ps5 = PS5(a.ps5, a.ftp_port, a.loader_port)
    try:
        if a.cmd in ("extract", "bench"):
            return start(ps5, a, a.cmd)
        if a.cmd == "watch":
            if not ps5.status():
                raise Fail("ps5xtract hasn't run on this PS5 yet")
            return watch(ps5)
        if a.cmd == "stop":
            f = ps5.ftp()
            ps5.put_text(f, BASE + "/stop", "")
            f.quit()
            print("asked ps5xtract to stop; `extract` with the same archive resumes")
        elif a.cmd == "log":
            print(ps5.get_text(BASE + "/log.txt") or "(no log yet)")
    except Fail as e:
        print(f"error: {e}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())

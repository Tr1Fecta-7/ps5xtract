# ps5xtract

Unpacks big `.7z` archives **on a jailbroken PS5**, on several CPU cores, straight from the
console's own storage. Made for game images (`.exfat`, `.ffpfs`) that were dumped and packed
with 7-Zip and that take hours to unpack with the usual on-console tools.

```
$ python3 ps5xtract.py --ps5 192.168.1.50 extract /data/homebrew/game.7z
/data/homebrew/game.7z: 90.6 GB packed, 180.7 GB unpacked
  -> /data/homebrew/game.exfat
started on the PS5 (it keeps going if you close this)
extracting  27.8%  50.2 GB / 180.7 GB  34.2 MB/s  ETA 1h05m
```

## How fast

A 90.6 GB `.7z` holding a 180.7 GB exFAT game image, unpacked on a PS5 Pro (firmware 13.60)
from and to its internal SSD:

| Tool | Time | Average speed |
| --- | --- | --- |
| A file manager's 7z helper payload | 4 h+ (estimate, still rising at 1%) | 10–20 MB/s |
| **ps5xtract**, 3 threads | **49.5 min** | **62.4 MB/s** |

Decode speed on the hardest part of the same archive (game data that barely compresses),
measured with `bench`:

| Threads | Speed |
| --- | --- |
| 1 | ~16 MB/s |
| 2 | 24 MB/s |
| **3** | **32 MB/s** |
| 4 | 14 MB/s |

Parts that compress well (empty space, padding) go several times faster than that, which is
why the whole archive averaged 62 MB/s.

**Why 3 threads, and why other tools look single-core:** in a payload's process, plain CPU
work scales across 4–5 cores without trouble, but memory doesn't. Each LZMA2 decoder needs its
own dictionary, as big as the one the archive was made with (256 MB for the archive above), and
with 4 of those in use the kernel started stalling the threads: each got ~25 s of CPU time per
block but took 60–130 s to finish it. 3 threads is the sweet spot for that archive. Archives
made with a smaller dictionary may do better with more; `bench` measures it on your own archive
and `--threads` changes it.

## Requirements

On the PS5:
- A jailbreak with an **ELF loader on port 9021**.
- [**ftpsrv**](https://github.com/ps5-payload-dev/ftpsrv) running (FTP on port 2121).
- Free space for the unpacked file. ps5xtract checks before it starts.

On your computer: **Python 3**. Nothing else to install.

The archive must be:
- **one file inside** (a folder around it is fine), like a single `.exfat` or `.ffpfs` image;
- **LZMA2**, 7-Zip's default, without filters (no BCJ/ARM64; 7-Zip only adds those for
  program files, not for disk images);
- packed by **7-Zip with more than one thread** to be faster than a single core. That's 7-Zip's
  default on any multi-core computer: it cuts the stream into independent blocks, and
  ps5xtract decodes those in parallel. An archive made with one thread still works, at
  single-thread speed.

Anything else (several files, other methods, encrypted archives) is refused with a message,
so use your usual tool for those.

## Usage

Get `ps5xtract-<version>.zip` from the [Releases](../../releases) page and unzip it. Keep
`ps5xtract.elf` next to `ps5xtract.py`; it's sent to the PS5 automatically.

```sh
# Unpack next to the archive (here: /data/homebrew/<name of the file inside>)
python3 ps5xtract.py --ps5 192.168.1.50 extract /data/homebrew/game.7z

# Somewhere else, or with a different thread count
python3 ps5xtract.py --ps5 192.168.1.50 extract /data/homebrew/game.7z --out /data/games/game.exfat --threads 2
```

| Command | What it does |
| --- | --- |
| `extract ARCHIVE [--out PATH] [--threads N]` | Unpack on the PS5. If it was stopped before, it resumes. |
| `bench ARCHIVE` | Decode a few blocks with 1, 2, 3 and 4 threads (nothing is written) and test the drive's write speed. Options: `--bench-threads 1,2,3,4`, `--blocks 8`, `--skip 4`, `--write-mb 2048` |
| `watch` | Show progress again |
| `stop` | Stop; run `extract` with the same archive to resume |
| `log` | Show the log on the PS5 |

All commands take `--ps5 IP` (and `--ftp-port` / `--loader-port` if yours differ).

You can close the terminal or turn off the computer once it has started: the work happens on
the PS5, which shows a notification every 10% and when it's done. Turn off rest mode while it
runs.

## Safety

- The output is written as `<out>.ps5xtract-part` and only renamed to its real name after its
  **CRC-32 matches the one stored in the archive**. A mismatch keeps the `.ps5xtract-part` file
  and reports it.
- **Resume:** every finished block is flushed to disk and recorded in
  `<out>.ps5xtract-progress`. After a crash, reboot, rest mode or `stop`, running `extract`
  again carries on from there.
- The archive is only read, never changed. Delete it yourself once the unpacked file works.
- An existing output file is never overwritten.

## How it works

- `ps5xtract.py` reads the archive's 7z header over FTP (a few KB from the start and end of
  the file), writes a job file to `/data/ps5xtract/job.txt` and sends `ps5xtract.elf` to the
  ELF loader.
- The payload walks the LZMA2 chunk headers and splits the stream wherever the dictionary is
  reset. Each piece decodes on its own, so worker threads take pieces in turn and write the
  output with `pwrite` at the right offset. The per-block CRCs are combined at the end and
  compared with the archive's.
- Progress goes to `/data/ps5xtract/status.txt` every second, the log to
  `/data/ps5xtract/log.txt`. Creating `/data/ps5xtract/stop` stops it.

## Building

```sh
make docker   # PS5 payload, with the SDK in Docker (no local SDK needed)
make          # PS5 payload with a local SDK: make PS5_PAYLOAD_SDK=/opt/ps5-payload-sdk
make test     # builds the same program for macOS/Linux and runs an end-to-end test
```

The test builds a multi-block archive the way 7-Zip does, extracts it with the native build,
stops it halfway, resumes it, compares the output byte for byte and checks that a wrong CRC is
caught.

Releases: push a tag like `v1.0.0` and GitHub Actions creates a draft release with the zip.

## License

GPLv3. See [LICENSE](LICENSE). The LZMA decoder in `src/lzma/` is Igor Pavlov's public-domain
LZMA SDK; see [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).

Use it for content you're entitled to, such as backups of games you own.

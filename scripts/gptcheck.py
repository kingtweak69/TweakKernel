#!/usr/bin/env python3
"""Checks a GPT disk image after growing: both headers valid (CRCs), the
backup header in the disk's last sector, the same entries in both copies,
and partition N reaching the last usable sector.

usage: gptcheck.py IMAGE N
"""
import struct
import sys
import zlib

SECTOR = 512


def header(img, lba):
    h = bytearray(img[lba * SECTOR:(lba + 1) * SECTOR])
    if h[:8] != b"EFI PART":
        raise SystemExit(f"no GPT header at LBA {lba}")
    size, crc = struct.unpack_from("<II", h, 12)
    h[16:20] = b"\0\0\0\0"
    if zlib.crc32(bytes(h[:size])) != crc:
        raise SystemExit(f"GPT header at LBA {lba}: bad CRC")
    my, alt, first, last = struct.unpack_from("<QQQQ", h, 24)
    ent, count, esize, ecrc = struct.unpack_from("<QIII", h, 72)
    entries = img[ent * SECTOR:ent * SECTOR + count * esize]
    if zlib.crc32(entries) != ecrc:
        raise SystemExit(f"GPT at LBA {lba}: bad entries CRC")
    if my != lba:
        raise SystemExit(f"GPT at LBA {lba} says it is at {my}")
    return alt, last, entries, esize


def main():
    path, n = sys.argv[1], int(sys.argv[2])
    img = open(path, "rb").read()
    disk = len(img) // SECTOR
    alt, last, entries, esize = header(img, 1)
    if alt != disk - 1:
        raise SystemExit(f"backup header expected at {disk - 1}, primary says {alt}")
    balt, blast, bentries, _ = header(img, disk - 1)
    if balt != 1 or blast != last or bentries != entries:
        raise SystemExit("the backup GPT differs from the primary")
    lo, hi = struct.unpack_from("<QQ", entries, (n - 1) * esize + 32)
    if hi != last:
        raise SystemExit(f"partition {n} ends at {hi}, the last usable sector is {last}")
    print(f"gpt ok: partition {n} {lo}..{hi} ({(hi - lo + 1) // 2048} MiB), backup at {disk - 1}")


if __name__ == "__main__":
    main()

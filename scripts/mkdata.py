#!/usr/bin/env python3
"""Build the data disk: GPT with a FAT32, a FAT16 and a TweakFS partition.

The kernel's NVMe driver, partition scanner and FAT driver read this disk at
boot; the host suite reads the same file. Contents are deterministic.

usage: mkdata.py OUT.img NAME=HOSTFILE ...
  NAME is a volume path such as "1:/Games/Tweak Test/Hello World.exe"
  (partition number, then a '/'-separated path). Directories are created.
  Long names get VFAT LFN entries; names that already fit 8.3 in upper case
  get only a short entry.
"""

import struct
import os
import sys
import zlib
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import tweakfs  # noqa: E402

SECTOR = 512
# TWEAKOS_DATA_ROOT_MIB grows the TweakFS root (default 64 MiB) for big
# test programs; the disk grows with it.
P1_LBA, P1_MIB = 2048, 40     # FAT32, 512-byte clusters (> 65525 clusters)
P2_LBA, P2_MIB = 2048 + 40 * 2048, 8  # FAT16, 1 KiB clusters
P3_LBA, P3_MIB = 2048 + 48 * 2048, int(os.environ.get("TWEAKOS_DATA_ROOT_MIB", "64"))  # TweakFS: the TweakOS Native root
DISK_MIB = max(128, 48 + P3_MIB + 16)

BASIC_DATA = "EBD0A0A2-B9E5-4433-87C0-68B6B72699C7"
TWEAKFS_TYPE = "54574B46-5331-4F53-8000-54574B4F5331"  # TweakFS v1 (TweakOS)


def guid(text: str) -> bytes:
    a, b, c, d, e = text.split("-")
    return (bytes.fromhex(a)[::-1] + bytes.fromhex(b)[::-1] + bytes.fromhex(c)[::-1]
            + bytes.fromhex(d) + bytes.fromhex(e))


def crc(data: bytes) -> int:
    return zlib.crc32(data) & 0xFFFFFFFF


SHORT_OK = set(b"ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789$%'-_@~`!(){}^#&")


def fits_83(name: str) -> bool:
    if name in (".", ".."):
        return True
    base, _, ext = name.partition(".")
    if "." in ext or not base or len(base) > 8 or len(ext) > 3:
        return False
    return all(c in SHORT_OK for c in (base + ext).encode("ascii", "replace"))


class Fat:
    """A FAT12/16/32 volume image built in memory."""

    def __init__(self, sectors: int, spc: int, fat32: bool, label: str) -> None:
        self.sectors = sectors
        self.spc = spc
        self.fat32 = fat32
        self.reserved = 32 if fat32 else 1
        self.nfats = 2
        self.root_entries = 0 if fat32 else 512
        self.root_sectors = (self.root_entries * 32 + SECTOR - 1) // SECTOR
        self.fatsz = 1
        while True:
            data = sectors - self.reserved - self.nfats * self.fatsz - self.root_sectors
            clusters = data // spc
            width = 4 if fat32 else 2
            need = ((clusters + 2) * width + SECTOR - 1) // SECTOR
            if need <= self.fatsz:
                break
            self.fatsz = need
        self.clusters = clusters
        kind = 12 if clusters < 4085 else 16 if clusters < 65525 else 32
        if kind != (32 if fat32 else 16):
            raise SystemExit(f"cluster count {clusters} gives FAT{kind}")
        self.data_lba = self.reserved + self.nfats * self.fatsz + self.root_sectors
        self.fat = [0] * (clusters + 2)
        self.fat[0] = 0x0FFFFFF8 if fat32 else 0xFFF8
        self.fat[1] = 0x0FFFFFFF if fat32 else 0xFFFF
        self.next = 2
        self.img = bytearray(sectors * SECTOR)
        self.label = label.upper()[:11].ljust(11)
        self.root_cluster = self._alloc(1)[0] if fat32 else None
        self.dirs = {(): []}  # path tuple -> list of 32-byte entries (bytes)
        self.dir_cluster = {(): self.root_cluster}
        self.shortnames = {(): set()}
        self.pending = []  # (dir path, entries) written at the end
        self.serial = 0x54574B07

    def _eoc(self) -> int:
        return 0x0FFFFFFF if self.fat32 else 0xFFFF

    def _alloc(self, n: int, stride: int = 1) -> list:
        """Allocates n clusters; stride > 1 leaves gaps (fragmentation)."""
        out = []
        c = self.next
        while len(out) < n:
            if c >= self.clusters + 2:
                raise SystemExit("volume full")
            if self.fat[c] == 0:
                out.append(c)
                self.fat[c] = -1
                c += stride
            else:
                c += 1
        for a, b in zip(out, out[1:]):
            self.fat[a] = b
        self.fat[out[-1]] = self._eoc()
        if stride == 1:
            self.next = out[-1] + 1
        return out

    def _write_chain(self, chain: list, data: bytes) -> None:
        per = self.spc * SECTOR
        for i, c in enumerate(chain):
            chunk = data[i * per:(i + 1) * per]
            off = (self.data_lba + (c - 2) * self.spc) * SECTOR
            self.img[off:off + len(chunk)] = chunk

    def _short(self, path: tuple, name: str) -> bytes:
        used = self.shortnames[path]
        if fits_83(name):
            base, _, ext = name.partition(".")
            raw = base.encode().ljust(8, b" ") + ext.encode().ljust(3, b" ")
        else:
            stem, dot, ext = name.rpartition(".")
            if not dot:
                stem, ext = name, ""
            clean = lambda s: "".join(c for c in s.upper() if c.encode("ascii", "ignore") and c.encode()[0] in SHORT_OK)
            stem, ext = clean(stem), clean(ext)[:3]
            for i in range(1, 1000):
                tail = f"~{i}"
                raw = (stem[:8 - len(tail)] + tail).encode().ljust(8, b" ") + ext.encode().ljust(3, b" ")
                if raw not in used:
                    break
        if raw in used:
            raise SystemExit(f"duplicate short name for {name}")
        used.add(raw)
        return raw

    @staticmethod
    def _sum(raw: bytes) -> int:
        s = 0
        for b in raw:
            s = (((s & 1) << 7) + (s >> 1) + b) & 0xFF
        return s

    def _entries(self, path: tuple, name: str, attr: int, cluster: int, size: int) -> list:
        raw = self._short(path, name) if name not in (".", "..") else name.encode().ljust(11, b" ")
        ents = []
        if not fits_83(name):
            units = list(name.encode("utf-16-le"))
            u16 = [units[i] | (units[i + 1] << 8) for i in range(0, len(units), 2)]
            u16.append(0)
            while len(u16) % 13:
                u16.append(0xFFFF)
            n = len(u16) // 13
            chk = self._sum(raw)
            for seq in range(n, 0, -1):
                part = u16[(seq - 1) * 13:seq * 13]
                e = bytearray(32)
                e[0] = seq | (0x40 if seq == n else 0)
                for k, off in enumerate((1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30)):
                    struct.pack_into("<H", e, off, part[k])
                e[11] = 0x0F
                e[13] = chk
                ents.append(bytes(e))
        e = bytearray(32)
        e[0:11] = raw
        e[11] = attr
        struct.pack_into("<H", e, 20, (cluster >> 16) & 0xFFFF if self.fat32 else 0)
        struct.pack_into("<H", e, 26, cluster & 0xFFFF)
        struct.pack_into("<I", e, 28, size)
        ents.append(bytes(e))
        return ents

    def mkdir(self, path: tuple) -> None:
        if path in self.dirs:
            return
        self.mkdir(path[:-1])
        cluster = self._alloc(1)[0]
        parent = path[:-1]
        self.dirs[parent].extend(self._entries(parent, path[-1], 0x10, cluster, 0))
        self.dirs[path] = []
        self.dir_cluster[path] = cluster
        self.shortnames[path] = set()
        self.dirs[path].extend(self._entries(path, ".", 0x10, cluster, 0))
        pc = self.dir_cluster[parent] if parent else 0
        self.dirs[path].extend(self._entries(path, "..", 0x10, pc or 0, 0))

    def add(self, path: tuple, data: bytes, stride: int = 1) -> None:
        self.mkdir(path[:-1])
        per = self.spc * SECTOR
        chain = self._alloc((len(data) + per - 1) // per, stride) if data else []
        if chain:
            self._write_chain(chain, data)
        self.dirs[path[:-1]].extend(self._entries(path[:-1], path[-1], 0x20, chain[0] if chain else 0, len(data)))

    def add_deleted(self, path: tuple) -> None:
        """A deleted entry (0xE5) the driver must skip."""
        e = bytearray(32)
        e[0:11] = b"\xE5ELETED TXT"
        e[11] = 0x20
        self.dirs[path].append(bytes(e))

    def finish(self) -> bytes:
        # The volume label lives in the root directory too.
        lab = bytearray(32)
        lab[0:11] = self.label.encode()
        lab[11] = 0x08
        self.dirs[()].insert(0, bytes(lab))
        per = self.spc * SECTOR
        for path, ents in self.dirs.items():
            blob = b"".join(ents)
            if path == () and not self.fat32:
                if len(blob) > self.root_sectors * SECTOR:
                    raise SystemExit("root directory full")
                off = (self.reserved + self.nfats * self.fatsz) * SECTOR
                self.img[off:off + len(blob)] = blob
                continue
            first = self.dir_cluster[path]
            chain = [first]
            need = max(1, (len(blob) + per - 1) // per)
            if need > 1:
                extra = self._alloc(need - 1)
                self.fat[first] = extra[0]
                chain += extra
            self._write_chain(chain, blob)
        self._boot()
        fat = bytearray(self.fatsz * SECTOR)
        for i, v in enumerate(self.fat):
            v = self._eoc() if v == -1 else v
            if self.fat32:
                struct.pack_into("<I", fat, i * 4, v)
            else:
                struct.pack_into("<H", fat, i * 2, v)
        for k in range(self.nfats):
            off = (self.reserved + k * self.fatsz) * SECTOR
            self.img[off:off + len(fat)] = fat
        return bytes(self.img)

    def _boot(self) -> None:
        b = bytearray(SECTOR)
        b[0:3] = b"\xEB\x58\x90" if self.fat32 else b"\xEB\x3C\x90"
        b[3:11] = b"TWEAKFS "
        struct.pack_into("<H", b, 11, SECTOR)
        b[13] = self.spc
        struct.pack_into("<H", b, 14, self.reserved)
        b[16] = self.nfats
        struct.pack_into("<H", b, 17, self.root_entries)
        if self.sectors < 65536 and not self.fat32:
            struct.pack_into("<H", b, 19, self.sectors)
        else:
            struct.pack_into("<I", b, 32, self.sectors)
        b[21] = 0xF8
        struct.pack_into("<H", b, 24, 63)
        struct.pack_into("<H", b, 26, 255)
        if self.fat32:
            struct.pack_into("<I", b, 36, self.fatsz)
            struct.pack_into("<I", b, 44, self.root_cluster)
            struct.pack_into("<H", b, 48, 1)
            struct.pack_into("<H", b, 50, 6)
            b[64] = 0x80
            b[66] = 0x29
            struct.pack_into("<I", b, 67, self.serial)
            b[71:82] = self.label.encode()
            b[82:90] = b"FAT32   "
        else:
            struct.pack_into("<H", b, 22, self.fatsz)
            b[36] = 0x80
            b[38] = 0x29
            struct.pack_into("<I", b, 39, self.serial)
            b[43:54] = self.label.encode()
            b[54:62] = b"FAT16   "
        b[510] = 0x55
        b[511] = 0xAA
        self.img[0:SECTOR] = b


def gpt(disk_sectors: int, parts: list) -> tuple:
    entries = bytearray(128 * 128)
    for i, (lba, sectors, name, ptype) in enumerate(parts):
        e = memoryview(entries)[i * 128:(i + 1) * 128]
        e[0:16] = guid(ptype)
        e[16:32] = struct.pack("<IHH8s", 0x7EA0C0DE + i, 0x7E4B, 0x4D07, b"TWEAKM7" + bytes([i]))
        struct.pack_into("<QQQ", e, 32, lba, lba + sectors - 1, 0)
        e[56:56 + 72] = name.encode("utf-16-le").ljust(72, b"\0")
    ecrc = crc(bytes(entries))

    def header(current: int, backup: int, entries_lba: int) -> bytes:
        h = bytearray(92)
        h[0:8] = b"EFI PART"
        struct.pack_into("<IIIIQQQQ", h, 8, 0x00010000, 92, 0, 0, current, backup, 34, disk_sectors - 34)
        h[56:72] = guid("54574B37-0000-4000-8000-0000000000D7")
        struct.pack_into("<QIII", h, 72, entries_lba, 128, 128, ecrc)
        struct.pack_into("<I", h, 16, crc(bytes(h)))
        return bytes(h).ljust(SECTOR, b"\0")

    primary = header(1, disk_sectors - 1, 2)
    backup = header(disk_sectors - 1, 1, disk_sectors - 33)
    mbr = bytearray(SECTOR)
    mbr[446 + 4] = 0xEE
    struct.pack_into("<II", mbr, 446 + 8, 1, min(disk_sectors - 1, 0xFFFFFFFF))
    mbr[510] = 0x55
    mbr[511] = 0xAA
    return bytes(mbr), primary, bytes(entries), backup


def main() -> None:
    if len(sys.argv) < 2:
        raise SystemExit(__doc__)
    out = sys.argv[1]
    disk_sectors = DISK_MIB * 2048
    p1 = Fat(P1_MIB * 2048, 1, True, "TWEAKGAMES")
    p2 = Fat(P2_MIB * 2048, 2, False, "TWEAKDATA2")
    vols = {1: p1, 2: p2}
    root_items = [("Users/", None), ("TweakOS/Config/", None)]
    for arg in sys.argv[2:]:
        name, _, host = arg.partition("=")
        part, _, path = name.partition(":")
        data = open(host, "rb").read()
        if int(part) == 3:
            root_items.append((path, data))
            continue
        vols[int(part)].add(tuple(x for x in path.split("/") if x), data)

    # Deterministic fixtures the kernel and host tests check byte for byte.
    readme = b"TweakKernel M7 data volume. This file is read from NVMe through GPT and FAT32.\n"
    p1.add(("Games", "Tweak Test", "Data", "readme.txt"), readme)
    pattern = bytes((i * 7 + (i >> 9)) & 0xFF for i in range(300 * 1024 + 123))
    filler = b"F" * (300 * 1024)
    # big.bin and filler.bin are interleaved cluster by cluster: big.bin's
    # chain is fragmented, so reads must follow the FAT, not assume runs.
    p1.add(("Games", "Tweak Test", "Data", "big.bin"), pattern, stride=2)
    p1.add(("Games", "Tweak Test", "Data", "filler.bin"), filler)
    p1.add(("SHORT.TXT",), b"8.3 only\n")
    p1.add_deleted(("Games", "Tweak Test", "Data"))
    p1.add(("Games", "Tweak Test", "Data", "Ünïcødé ñame.txt"), b"utf-8 lfn\n")
    p2.add(("hello.txt",), b"hello from FAT16\n")

    img = bytearray(disk_sectors * SECTOR)
    mbr, primary, entries, backup = gpt(disk_sectors, [
        (P1_LBA, P1_MIB * 2048, "TweakGames", BASIC_DATA),
        (P2_LBA, P2_MIB * 2048, "TweakData2", BASIC_DATA),
        (P3_LBA, P3_MIB * 2048, "TweakOS", TWEAKFS_TYPE),
    ])
    img[0:SECTOR] = mbr
    img[SECTOR:2 * SECTOR] = primary
    img[2 * SECTOR:2 * SECTOR + len(entries)] = entries
    img[(disk_sectors - 33) * SECTOR:(disk_sectors - 1) * SECTOR] = entries
    img[(disk_sectors - 1) * SECTOR:] = backup
    v1 = p1.finish()
    v2 = p2.finish()
    img[P1_LBA * SECTOR:P1_LBA * SECTOR + len(v1)] = v1
    img[P2_LBA * SECTOR:P2_LBA * SECTOR + len(v2)] = v2
    v3 = tweakfs.mkfs(P3_MIB * 256, "TWEAKOS", root_items)
    img[P3_LBA * SECTOR:P3_LBA * SECTOR + len(v3)] = v3
    with open(out, "wb") as f:
        f.write(img)


if __name__ == "__main__":
    main()

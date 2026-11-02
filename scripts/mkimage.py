#!/usr/bin/env python3
"""Build a GPT disk that boots TweakKernel from UEFI and from a legacy BIOS.

UEFI: the ESP holds EFI/BOOT/BOOTX64.EFI and EFI/TWEAK/KERNEL.ELF.
BIOS: the protective MBR's boot code is TweakBoot stage 1, and a BIOS boot
partition (GUID 21686148-6449-6E6F-744E-656564454649) holds stage 2 in
its first 64 sectors followed by the raw kernel ELF. The disk locations
are patched into both stages here.

usage: mkimage.py BOOTX64.EFI KERNEL.ELF disk.img [MBR.BIN STAGE2.BIN]
"""

import struct
import sys
import zlib
from pathlib import Path


def checksum(data: bytes) -> int:
    return zlib.crc32(data) & 0xFFFFFFFF


def guid(text: str) -> bytes:
    a, b, c, d, e = text.split("-")
    return bytes.fromhex(a)[::-1] + bytes.fromhex(b)[::-1] + bytes.fromhex(c)[::-1] + bytes.fromhex(d) + bytes.fromhex(e)


def name83(stem: str, ext: str) -> bytes:
    raw = stem.upper().encode("ascii")[:8].ljust(8, b" ") + ext.upper().encode("ascii")[:3].ljust(3, b" ")
    if len(raw) != 11:
        raise SystemExit(f"bad 8.3 name {stem}.{ext}")
    return raw


class Fat16:
    def __init__(self, total_sectors: int) -> None:
        self.total = total_sectors
        self.spc = 4
        self.reserved = 1
        self.root_entries = 512
        self.nfats = 2
        self.root_sectors = (self.root_entries * 32) // 512
        self.spf = 1
        while True:
            data = self.total - self.reserved - self.nfats * self.spf - self.root_sectors
            clusters = data // self.spc
            need = (clusters * 2 + 511) // 512
            if need <= self.spf:
                self.clusters = clusters
                break
            self.spf = need
        if not (4085 <= self.clusters <= 65524):
            raise SystemExit(f"cluster count {self.clusters} is outside FAT16")
        self.blob = bytearray(self.total * 512)
        self.fat = [0] * (self.spf * 512 // 2)
        self.fat[0] = 0xFFF8
        self.fat[1] = 0xFFFF
        self.next_cluster = 2
        self._boot()
        self.root = bytearray(self.root_sectors * 512)
        self.dirs: dict[tuple[str, ...], tuple[int | None, bytearray]] = {(): (None, self.root)}

    def _boot(self) -> None:
        b = bytearray(512)
        b[0:3] = b"\xEB\x3C\x90"
        b[3:11] = b"TWEAKFS "
        struct.pack_into("<H", b, 11, 512)
        b[13] = self.spc
        struct.pack_into("<H", b, 14, self.reserved)
        b[16] = self.nfats
        struct.pack_into("<H", b, 17, self.root_entries)
        struct.pack_into("<H", b, 19, 0)
        b[21] = 0xF8
        struct.pack_into("<H", b, 22, self.spf)
        struct.pack_into("<H", b, 24, 32)
        struct.pack_into("<H", b, 26, 64)
        struct.pack_into("<I", b, 32, self.total)
        b[36] = 0x80
        b[38] = 0x29
        struct.pack_into("<I", b, 39, 0x54574B01)
        b[43:54] = b"TWEAKKERNEL"
        b[54:62] = b"FAT16   "
        b[510] = 0x55
        b[511] = 0xAA
        self.blob[0:512] = b

    def _alloc(self, data: bytes) -> int:
        per = self.spc * 512
        clusters = []
        view = memoryview(data)
        off = 0
        while True:
            if self.next_cluster - 2 >= self.clusters:
                raise SystemExit("ESP filesystem is full")
            c = self.next_cluster
            self.next_cluster += 1
            clusters.append(c)
            chunk = view[off : off + per]
            base = self._cluster_off(c)
            self.blob[base : base + len(chunk)] = chunk
            off += len(chunk)
            if off >= len(data):
                break
        for i, c in enumerate(clusters):
            self.fat[c] = 0xFFFF if i + 1 == len(clusters) else clusters[i + 1]
        return clusters[0]

    def _cluster_off(self, cluster: int) -> int:
        data_lba = self.reserved + self.nfats * self.spf + self.root_sectors
        return (data_lba + (cluster - 2) * self.spc) * 512

    def _dir(self, path: tuple[str, ...]) -> bytearray:
        if path not in self.dirs:
            raise SystemExit(f"missing directory {path}")
        return self.dirs[path][1]

    def mkdir(self, path: tuple[str, ...]) -> None:
        if path in self.dirs:
            return
        parent = path[:-1]
        parent_cluster, parent_buf = self.dirs[parent]
        raw = bytearray(self.spc * 512)
        cluster = self._alloc(raw)
        # alloc copied the empty buffer; keep the live directory buffer and write it back later
        self.dirs[path] = (cluster, raw)
        dot = self._entry(b".          ", 0x10, cluster, 0)
        parent_c = 0 if parent_cluster is None else parent_cluster
        dotdot = self._entry(b"..         ", 0x10, parent_c, 0)
        raw[0:32] = dot
        raw[32:64] = dotdot
        self._add_entry(parent_buf, self._entry(name83(path[-1], ""), 0x10, cluster, 0))
        self._store_dir(parent)
        self._store_dir(path)

    def add_file(self, path: tuple[str, ...], stem: str, ext: str, data: bytes) -> None:
        cluster = self._alloc(data if data else b"\0")
        entry = self._entry(name83(stem, ext), 0x20, cluster, len(data))
        self._add_entry(self._dir(path), entry)
        self._store_dir(path)

    def _entry(self, name: bytes, attr: int, cluster: int, size: int) -> bytes:
        raw = bytearray(32)
        raw[0:11] = name
        raw[11] = attr
        struct.pack_into("<H", raw, 26, cluster & 0xFFFF)
        struct.pack_into("<I", raw, 28, size)
        return bytes(raw)

    def _add_entry(self, buf: bytearray, entry: bytes) -> None:
        for off in range(0, len(buf), 32):
            if buf[off] in (0x00, 0xE5):
                buf[off : off + 32] = entry
                return
        raise SystemExit("directory full")

    def _store_dir(self, path: tuple[str, ...]) -> None:
        cluster, buf = self.dirs[path]
        if cluster is None:
            return
        base = self._cluster_off(cluster)
        self.blob[base : base + len(buf)] = buf

    def finish(self) -> bytes:
        root_off = (self.reserved + self.nfats * self.spf) * 512
        self.blob[root_off : root_off + len(self.root)] = self.root
        fat_bytes = b"".join(struct.pack("<H", v & 0xFFFF) for v in self.fat)
        for i in range(self.nfats):
            off = (self.reserved + i * self.spf) * 512
            self.blob[off : off + len(fat_bytes)] = fat_bytes
        return bytes(self.blob)


STAGE2_SECTORS = 64


def gpt(fat: bytes, bios: tuple[bytes, bytes, bytes] | None = None) -> bytes:
    sector = 512
    part_start = 2048
    part_sectors = len(fat) // sector
    bios_start = part_start + part_sectors
    bios_blob = b""
    if bios is not None:
        mbr_code, stage2, kernel = bios
        if len(mbr_code) != 440:
            raise SystemExit(f"stage 1 must be 440 bytes, got {len(mbr_code)}")
        if len(stage2) > STAGE2_SECTORS * sector:
            raise SystemExit(f"stage 2 is {len(stage2)} bytes; at most {STAGE2_SECTORS * sector}")
        if stage2[4:8] != b"TWK2":
            raise SystemExit("stage 2 has no TWK2 header")
        st2 = bytearray(stage2)
        struct.pack_into("<QI", st2, 8, bios_start + STAGE2_SECTORS, len(kernel))
        bios_blob = bytes(st2).ljust(STAGE2_SECTORS * sector, b"\0") + kernel
        bios_blob = bios_blob.ljust((len(bios_blob) + 2047) // 2048 * 2048, b"\0")
    bios_sectors = len(bios_blob) // sector
    disk_sectors = bios_start + bios_sectors + 34
    disk = bytearray(disk_sectors * sector)
    disk[part_start * sector : part_start * sector + len(fat)] = fat
    disk[bios_start * sector : bios_start * sector + len(bios_blob)] = bios_blob
    esp = guid("C12A7328-F81F-11D2-BA4B-00A0C93EC93B")
    unique = guid("12345678-1234-1234-1234-123456789ABC")
    disk_guid = guid("AABBCCDD-EEFF-0011-2233-445566778899")
    part_end = part_start + part_sectors - 1
    label = "EFI SYSTEM".encode("utf-16le").ljust(72, b"\0")
    entry = struct.pack("<16s16sQQQ72s", esp, unique, part_start, part_end, 0, label)
    if bios_blob:
        bios_type = guid("21686148-6449-6E6F-744E-656564454649")
        bios_unique = guid("12345678-1234-1234-1234-123456789ABD")
        bios_label = "TWEAKBOOT BIOS".encode("utf-16le").ljust(72, b"\0")
        entry += struct.pack("<16s16sQQQ72s", bios_type, bios_unique, bios_start, bios_start + bios_sectors - 1, 0, bios_label)
    entries = entry.ljust(128 * 128, b"\0")
    ecrc = checksum(entries)

    def header(current: int, backup: int, entry_lba: int) -> bytes:
        hdr = bytearray(512)
        hdr[0:8] = b"EFI PART"
        struct.pack_into("<I", hdr, 8, 0x00010000)
        struct.pack_into("<I", hdr, 12, 92)
        struct.pack_into("<Q", hdr, 24, current)
        struct.pack_into("<Q", hdr, 32, backup)
        struct.pack_into("<Q", hdr, 40, 34)
        struct.pack_into("<Q", hdr, 48, disk_sectors - 34)
        hdr[56:72] = disk_guid
        struct.pack_into("<Q", hdr, 72, entry_lba)
        struct.pack_into("<I", hdr, 80, 128)
        struct.pack_into("<I", hdr, 84, 128)
        struct.pack_into("<I", hdr, 88, ecrc)
        struct.pack_into("<I", hdr, 16, checksum(bytes(hdr[:92])))
        return bytes(hdr)

    primary = header(1, disk_sectors - 1, 2)
    backup_entries = disk_sectors - 33
    backup = header(disk_sectors - 1, 1, backup_entries)
    mbr = bytearray(512)
    if bios is not None:
        mbr[0:440] = bios[0]
        struct.pack_into("<QH", mbr, 0x1A8, bios_start, (len(bios[1]) + sector - 1) // sector)
    mbr[446] = 0x00
    mbr[450] = 0xEE
    mbr[451:454] = b"\xFF\xFF\xFF"
    struct.pack_into("<I", mbr, 454, 1)
    struct.pack_into("<I", mbr, 458, disk_sectors - 1)
    mbr[510] = 0x55
    mbr[511] = 0xAA
    disk[0:512] = mbr
    disk[512:1024] = primary
    disk[1024 : 1024 + len(entries)] = entries
    disk[backup_entries * sector : backup_entries * sector + len(entries)] = entries
    disk[(disk_sectors - 1) * sector : disk_sectors * sector] = backup
    return bytes(disk)


def main() -> None:
    if len(sys.argv) not in (4, 6):
        raise SystemExit("usage: mkimage.py BOOTX64.EFI KERNEL.ELF disk.img [MBR.BIN STAGE2.BIN]")
    boot = Path(sys.argv[1]).read_bytes()
    kernel = Path(sys.argv[2]).read_bytes()
    fat = Fat16(65536)
    fat.mkdir(("EFI",))
    fat.mkdir(("EFI", "BOOT"))
    fat.mkdir(("EFI", "TWEAK"))
    fat.add_file(("EFI", "BOOT"), "BOOTX64", "EFI", boot)
    fat.add_file(("EFI", "TWEAK"), "KERNEL", "ELF", kernel)
    bios = None
    if len(sys.argv) == 6:
        bios = (Path(sys.argv[4]).read_bytes(), Path(sys.argv[5]).read_bytes(), kernel)
    Path(sys.argv[3]).write_bytes(gpt(fat.finish(), bios))


if __name__ == "__main__":
    main()

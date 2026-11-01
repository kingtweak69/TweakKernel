#!/usr/bin/env python3
"""A simulated Ventoy boot for make qemu (Ventoy itself does not run here).

usage: mkventoy.py BOOTX64.EFI KERNEL.ELF IMAGE.img OUT_BOOT.img OUT_DISK.img
       mkventoy.py --ram BOOTX64.EFI KERNEL.ELF IMAGE.img OUT_BOOT.img
       mkventoy.py --extract OUT_DISK.img OUT_IMAGE.img

OUT_DISK.img stands in for a Ventoy stick: Ventoy's disk GUID at offset
0x180 of sector 0, and IMAGE.img stored on it in three out-of-order
fragments, as a fragmented file on Ventoy's exFAT partition would be.
OUT_BOOT.img is a small EFI disk with the loader, the kernel and
EFI/TWEAK/VTOYTEST.BIN: the 512-byte VentoyOsParam block (Ventoy's layout,
GUID and checksum) followed by the image location data, which is what the
loader otherwise reads from Ventoy's UEFI variable. --extract reassembles the
image from the disk, to check what the kernel wrote into it.

--ram stands in for Ventoy's memdisk mode (the image copied into memory):
OUT_BOOT.img carries the image itself as EFI/TWEAK/VTOYRAM.IMG, which the
loader reads into memory and hands over as Ventoy's RAM disk.
"""

import struct
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import mkimage  # noqa: E402

SECTOR = 512
ISECT = 2048  # Ventoy's image sector size
VTOY_GUID = struct.pack("<IHH8s", 0x77772020, 0x2E77, 0x6576, bytes([0x6E, 0x74, 0x6F, 0x79, 0x2E, 0x6E, 0x65, 0x74]))
DISK_GUID = bytes(range(0xA0, 0xB0))
PATH = "/TweakOS/tweakos-usb.img"


def layout(image_sectors: int) -> list:
    """(image_start_sector, count, disk_start_sector) in ISECT units for the
    image, 512-byte disk sectors on the disk: three fragments, the middle
    one first on disk, with gaps between them."""
    n = image_sectors
    a, b = n // 3, 2 * n // 3
    base = 4096  # past a pretend partition start
    frag = [(0, a), (a, b - a), (b, n - b)]
    order = [1, 0, 2]  # where each lands on disk
    regions, at = [None] * 3, base
    for idx in order:
        start, count = frag[idx]
        regions[idx] = (start, count, at)
        at += count * (ISECT // SECTOR) + 8192  # a 4 MiB gap
    return regions, at


def build(boot_efi: str, kernel: str, image: str, out_boot: str, out_disk: str) -> None:
    img = Path(image).read_bytes()
    isectors = (len(img) + ISECT - 1) // ISECT
    img = img.ljust(isectors * ISECT, b"\0")
    regions, end = layout(isectors)
    disk = bytearray((end + 2048) * SECTOR)
    disk[0x180:0x190] = DISK_GUID
    disk[510:512] = b"\x55\xaa"
    for start, count, at in regions:
        disk[at * SECTOR:(at + count * 4) * SECTOR] = img[start * ISECT:(start + count) * ISECT]
    Path(out_disk).write_bytes(disk)

    p = bytearray(512)
    p[0:16] = VTOY_GUID
    p[17:33] = DISK_GUID
    struct.pack_into("<QHH", p, 33, len(disk), 1, 0)
    path = PATH.encode()
    p[45:45 + len(path)] = path
    struct.pack_into("<QQI", p, 429, len(Path(image).read_bytes()), 0, 0)  # location addr/len: unused here
    p[16] = (0x100 - sum(p) % 256) % 256
    assert sum(p) % 256 == 0
    loc = VTOY_GUID + struct.pack("<III", ISECT, SECTOR, len(regions))
    for start, count, at in regions:
        loc += struct.pack("<IIQ", count, start, at)

    fat = mkimage.Fat16(65536)
    fat.mkdir(("EFI",))
    fat.mkdir(("EFI", "BOOT"))
    fat.mkdir(("EFI", "TWEAK"))
    fat.add_file(("EFI", "BOOT"), "BOOTX64", "EFI", Path(boot_efi).read_bytes())
    fat.add_file(("EFI", "TWEAK"), "KERNEL", "ELF", Path(kernel).read_bytes())
    fat.add_file(("EFI", "TWEAK"), "VTOYTEST", "BIN", bytes(p) + loc)
    Path(out_boot).write_bytes(mkimage.gpt(fat.finish()))


def build_ram(boot_efi: str, kernel: str, image: str, out_boot: str) -> None:
    img = Path(image).read_bytes()
    # FAT16 with 2 KiB clusters: at most 65524 clusters (about 128 MiB).
    sectors = max(65536, (len(img) + (8 << 20)) // SECTOR)
    if sectors > 4 * 65500:
        raise SystemExit("image too large for the memdisk test disk")
    fat = mkimage.Fat16(sectors)
    fat.mkdir(("EFI",))
    fat.mkdir(("EFI", "BOOT"))
    fat.mkdir(("EFI", "TWEAK"))
    fat.add_file(("EFI", "BOOT"), "BOOTX64", "EFI", Path(boot_efi).read_bytes())
    fat.add_file(("EFI", "TWEAK"), "KERNEL", "ELF", Path(kernel).read_bytes())
    fat.add_file(("EFI", "TWEAK"), "VTOYRAM", "IMG", img)
    Path(out_boot).write_bytes(mkimage.gpt(fat.finish()))


def extract(disk_path: str, out: str) -> None:
    disk = Path(disk_path).read_bytes()
    size = None
    # The image size is not on the disk; rebuild it from the layout of the
    # same image size the build used (the regions cover whole ISECT units).
    for n in range(1, 1 << 20):
        regions, end = layout(n)
        if (end + 2048) * SECTOR == len(disk):
            size = n
            break
    if size is None:
        raise SystemExit("not a disk made by mkventoy.py")
    img = bytearray(size * ISECT)
    for start, count, at in regions:
        img[start * ISECT:(start + count) * ISECT] = disk[at * SECTOR:(at + count * 4) * SECTOR]
    Path(out).write_bytes(img)


if __name__ == "__main__":
    if len(sys.argv) == 4 and sys.argv[1] == "--extract":
        extract(sys.argv[2], sys.argv[3])
    elif len(sys.argv) == 6 and sys.argv[1] == "--ram":
        build_ram(*sys.argv[2:])
    elif len(sys.argv) == 6:
        build(*sys.argv[1:])
    else:
        raise SystemExit(__doc__)

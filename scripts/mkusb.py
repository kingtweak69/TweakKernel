#!/usr/bin/env python3
"""Build a TweakOS Native USB stick image: a GPT disk with the EFI system
partition (the TweakKernel loader and kernel) and a TweakFS root partition.

usage: mkusb.py BOOTX64.EFI KERNEL.ELF OUT.img [PATH=HOSTFILE ...]
  PATH is a path on the TweakFS root, such as "TweakOS/System/init".

The kernel reads the stick through USB mass storage (M16) and starts init
from its TweakFS partition, so nothing has to be installed on the machine.

BIOS boot (0.20.0): when mbr.bin and stage2.bin sit next to BOOTX64.EFI
(the TweakKernel build directory), the image also boots on PC BIOS
machines and VPSes. The protective MBR gets the boot code, and a BIOS boot
partition holds stage 2 and a copy of the kernel. Since 0.20.1 it sits
between the EFI partition and the root, so the root is the last partition
and the kernel can grow it to fill a bigger disk (a VPS).
"""

import struct
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import mkdata  # noqa: E402
import mkimage  # noqa: E402
import tweakfs  # noqa: E402

SECTOR = 512
ESP_LBA, ESP_SECTORS = 2048, 65536          # 32 MiB FAT16
import os  # noqa: E402
BIOS_LBA = 2048 + 65536                      # the BIOS boot partition
ROOT_LBA = BIOS_LBA + 8192                   # 75776: the TweakFS root, last
ROOT_MIB = int(os.environ.get("TWEAK_ROOT_MIB", "192"))  # TweakFS root (smaller for tests)
ESP_TYPE = "C12A7328-F81F-11D2-BA4B-00A0C93EC93B"
BIOS_TYPE = "21686148-6449-6E6F-744E-656564454649"  # "Hah!IdontNeedEFI": BIOS boot
BIOS_SECTORS = 8192                          # 4 MiB: stage 2, then the kernel
BIOS_KERNEL_OFF = 128                        # the kernel's sector in it


def bios_parts(boot_path: str, kernel: bytes):
    """(mbr code, stage 2) from next to BOOTX64.EFI, or None."""
    d = Path(boot_path).resolve().parent
    mbr, stage2 = d / "mbr.bin", d / "stage2.bin"
    if not (mbr.exists() and stage2.exists()):
        return None
    code, s2 = mbr.read_bytes(), bytearray(stage2.read_bytes())
    if len(code) > 440 or s2[8:16] != b"TWKBIOS1":
        raise SystemExit("mbr.bin or stage2.bin is not TweakOS's")
    if len(s2) > BIOS_KERNEL_OFF * SECTOR or len(kernel) > (BIOS_SECTORS - BIOS_KERNEL_OFF) * SECTOR:
        raise SystemExit("stage 2 or the kernel does not fit the BIOS boot partition")
    return code, s2


def add_bios_boot(img: bytearray, bios, bios_lba: int, kernel: bytes) -> None:
    code, s2 = bios
    struct.pack_into("<QQ", s2, 16, bios_lba + BIOS_KERNEL_OFF, len(kernel))
    img[0:len(code)] = code
    # The partition table and signature that mkdata.gpt wrote stay; the
    # stage 2 location goes where mbr.S reads it.
    struct.pack_into("<QH", img, 0x1A0, bios_lba, (len(s2) + SECTOR - 1) // SECTOR)
    at = bios_lba * SECTOR
    img[at:at + len(s2)] = s2
    at = (bios_lba + BIOS_KERNEL_OFF) * SECTOR
    img[at:at + len(kernel)] = kernel


def main() -> None:
    if len(sys.argv) < 4:
        raise SystemExit(__doc__)
    boot = Path(sys.argv[1]).read_bytes()
    kernel = Path(sys.argv[2]).read_bytes()
    out = sys.argv[3]
    fat = mkimage.Fat16(ESP_SECTORS)
    fat.mkdir(("EFI",))
    fat.mkdir(("EFI", "BOOT"))
    fat.mkdir(("EFI", "TWEAK"))
    fat.add_file(("EFI", "BOOT"), "BOOTX64", "EFI", boot)
    fat.add_file(("EFI", "TWEAK"), "KERNEL", "ELF", kernel)
    esp = fat.finish()

    items = [("Users/", None), ("TweakOS/Config/", None)]
    for arg in sys.argv[4:]:
        path, _, host = arg.partition("=")
        items.append((path, Path(host).read_bytes()))
    root = tweakfs.mkfs(ROOT_MIB * 256, "TWEAKOS", items)

    bios = bios_parts(sys.argv[1], kernel)
    bios_lba = BIOS_LBA
    parts = [(ESP_LBA, ESP_SECTORS, "EFI system", ESP_TYPE)]
    if bios:
        parts.append((bios_lba, BIOS_SECTORS, "BIOS boot", BIOS_TYPE))
    parts.append((ROOT_LBA, ROOT_MIB * 2048, "TweakOS", mkdata.TWEAKFS_TYPE))
    disk_sectors = ROOT_LBA + ROOT_MIB * 2048 + 34
    img = bytearray(disk_sectors * SECTOR)
    mbr, primary, entries, backup = mkdata.gpt(disk_sectors, parts)
    img[0:SECTOR] = mbr
    img[SECTOR:2 * SECTOR] = primary
    img[2 * SECTOR:2 * SECTOR + len(entries)] = entries
    img[(disk_sectors - 33) * SECTOR:(disk_sectors - 1) * SECTOR] = entries
    img[(disk_sectors - 1) * SECTOR:] = backup
    img[ESP_LBA * SECTOR:ESP_LBA * SECTOR + len(esp)] = esp
    img[ROOT_LBA * SECTOR:ROOT_LBA * SECTOR + len(root)] = root
    if bios:
        add_bios_boot(img, bios, bios_lba, kernel)
    Path(out).write_bytes(img)


if __name__ == "__main__":
    main()

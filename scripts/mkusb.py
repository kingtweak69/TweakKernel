#!/usr/bin/env python3
"""Build a TweakOS Native USB stick image: a GPT disk with the EFI system
partition (the TweakKernel loader and kernel) and a TweakFS root partition.

usage: mkusb.py BOOTX64.EFI KERNEL.ELF OUT.img [PATH=HOSTFILE ...]
  PATH is a path on the TweakFS root, such as "TweakOS/System/init".

The kernel reads the stick through USB mass storage (M16) and starts init
from its TweakFS partition, so nothing has to be installed on the machine.
"""

import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import mkdata  # noqa: E402
import mkimage  # noqa: E402
import tweakfs  # noqa: E402

SECTOR = 512
ESP_LBA, ESP_SECTORS = 2048, 65536          # 32 MiB FAT16
import os  # noqa: E402
ROOT_LBA = 2048 + 65536
ROOT_MIB = int(os.environ.get("TWEAK_ROOT_MIB", "192"))  # TweakFS root (smaller for tests)
ESP_TYPE = "C12A7328-F81F-11D2-BA4B-00A0C93EC93B"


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

    disk_sectors = ROOT_LBA + ROOT_MIB * 2048 + 34
    img = bytearray(disk_sectors * SECTOR)
    mbr, primary, entries, backup = mkdata.gpt(disk_sectors, [
        (ESP_LBA, ESP_SECTORS, "EFI system", ESP_TYPE),
        (ROOT_LBA, ROOT_MIB * 2048, "TweakOS", mkdata.TWEAKFS_TYPE),
    ])
    img[0:SECTOR] = mbr
    img[SECTOR:2 * SECTOR] = primary
    img[2 * SECTOR:2 * SECTOR + len(entries)] = entries
    img[(disk_sectors - 33) * SECTOR:(disk_sectors - 1) * SECTOR] = entries
    img[(disk_sectors - 1) * SECTOR:] = backup
    img[ESP_LBA * SECTOR:ESP_LBA * SECTOR + len(esp)] = esp
    img[ROOT_LBA * SECTOR:ROOT_LBA * SECTOR + len(root)] = root
    Path(out).write_bytes(img)


if __name__ == "__main__":
    main()

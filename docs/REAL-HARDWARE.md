# Booting TweakKernel on a real PC

TweakKernel is an x86-64 UEFI kernel. It runs on Intel and AMD PCs and
laptops that boot UEFI. It does not run on Macs with Apple chips.

## What the boot stick does today

`build/disk.img` is a whole-disk image: a GPT disk with one EFI system
partition holding the TweakKernel loader (`EFI/BOOT/BOOTX64.EFI`) and the
kernel. Written to a USB stick, it boots the kernel.

The kernel then:

- **On screen:** prints its boot log on the firmware's framebuffer. The log
  covers memory, the display mode, the timer, the PCI devices it drives
  (NVMe, xHCI) and the CPU, then the kernel self-tests (M1–M5).
- **Disks:** finds the machine's NVMe drives and lists their partitions
  and volumes.
- **USB:** finds USB keyboards, mice and hubs. A PS/2 keyboard works too;
  many laptop keyboards are PS/2 inside.
- **TweakOS:** looks for TweakOS (`TweakOS/System/init`) on every volume.
  The stick does not carry TweakOS yet, because the kernel has no USB
  storage driver, and your own drive has none. So the boot ends with:

```text
TweakKernel 0.15.0-m15 is running on this machine.
  cpu      <your CPU>
  memory   <N> MiB usable
  display  <W>x<H>
  disk     nvme0, <N> MiB
  volume   0: fat "<label>" (read-only here)
  usb      <N> devices: <N> keyboards, <N> mice, <N> hubs
No TweakOS root was found on these disks, so there is no shell to
start. Your disks were only read, never written. ...
```

**Your drives are not written.** The kernel writes only to TweakFS
volumes. FAT, NTFS and every other partition are opened read-only or not
at all. This is tested: the fifth boot of `make qemu` is a machine whose
NVMe drive has an EFI partition and other data. It boots the stick, and the
drive's SHA-256 is checked to be the same afterwards. The screenshot of the
final report is `build/laptop.png`. Still, this is the first time it meets your hardware,
so have backups, as you would for any experimental OS.

## Writing the stick

**The stick is erased.** Use one with nothing you need (64 MB is enough).

- **Windows:** [Rufus](https://rufus.ie). Choose the stick and `disk.img`,
  and answer "DD image" if Rufus asks. balenaEtcher works too.
- **Linux:** `sudo dd if=disk.img of=/dev/sdX bs=4M conv=fsync status=progress`,
  where `/dev/sdX` is the stick, not a partition. Check with `lsblk` first:
  the wrong device destroys that disk.
- **macOS (Intel):** balenaEtcher.

## Booting it

1. **Turn off Secure Boot.** It's in the firmware setup (usually F2, Del or
   F10 at power-on), under Security or Boot. TweakKernel's loader is not
   signed. You can turn it back on afterwards.
2. **Pick the stick in the one-time boot menu.** It is often F12 (Dell,
   Lenovo, Acer), F9 (HP) or Esc/F8 (ASUS). It may be listed as "UEFI: <stick
   name>".
3. **Watch the log.** To turn the machine off, hold the power button.
   Nothing needs shutting down.

## What to report

A photo of the final screen is the most useful thing; it summarises the
hardware. Also useful:

- **The lines to look for:**
  - `fb:` (display),
  - `hw: cpu …, memory … MiB`,
  - `storage:` and `vol:` (drives and volumes),
  - `usb:` (USB devices),
  - `ps2:` (PS/2 controller),
  - any `PANIC` or `FAIL`.
- **If the screen stays black or the machine resets,** note how far the log
  got.
- **Known gaps on real hardware:**
  - only NVMe drives are read (no SATA/AHCI yet);
  - one CPU core is used;
  - the timer and interrupts use the legacy PIT and 8259 PIC, which nearly
    every PC still provides;
  - touchpads that aren't USB or PS/2 mice (I2C-HID) are not supported.

## Next: TweakOS on the stick

The next milestone adds USB mass storage (Bulk-Only Transport, SCSI) to the
xHCI driver, so one stick holds both the EFI partition and a TweakFS root.
The kernel then starts init and the session shell from the stick, and
nothing is installed on the laptop's own drive.

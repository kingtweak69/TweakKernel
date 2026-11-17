# Booting TweakKernel on a real PC

TweakKernel is an x86-64 UEFI kernel. It runs on Intel and AMD PCs and
laptops that boot UEFI. It does not run on Macs with Apple chips.

## The two images

| Image | Made by | What it boots |
|---|---|---|
| `build/tweakos-usb.img` (about 225 MB) | `make usb` | **TweakOS Native from the stick.** The EFI partition (loader and kernel) and a TweakFS root with init, the session shell and a Windows test program. The kernel reads and writes the stick through USB mass storage (M16), starts the shell, and what you save stays on the stick. |
| `build/disk.img` (about 35 MB) | `make` | **The kernel only.** It boots, runs its self-tests and shows a hardware summary. There is no shell, because there is no TweakOS root. |

On a machine without TweakOS, the kernel-only image ends with:

```text
TweakKernel 0.16.0-m16 is running on this machine.
  cpu      <your CPU>
  memory   <N> MiB usable
  display  <W>x<H>
  disk     nvme0, <N> MiB
  volume   0: fat "<label>" (read-only here)
  usb      <N> devices: <N> keyboards, <N> mice, <N> hubs
No TweakOS root was found on these disks, so there is no shell to
start. Your disks were only read, never written. ...
```

### Ventoy

Put `tweakos-usb.img` (uncompressed) on the Ventoy stick like any other
image. TweakKernel 0.16.3 and later find their root inside it:

- **Normal mode** (just press Enter). Ventoy leaves a note for the booted
  system: which disk the image is on, and where each run of the image's
  sectors lies on that disk. That note is the UEFI variable
  `VentoyOsParam`, the same one Linux ISOs use. The loader passes it on,
  and the kernel finds the Ventoy stick (Ventoy's disk GUID at offset 0x180
  of its first sector). It then serves the image as a disk of its own,
  `vtoy0`. Reads and writes go to the image file in place, so what you save
  stays on the stick. The file never changes size or position, so Ventoy's
  own partition is not disturbed.
- **Memdisk mode** (`Ctrl+D` in Ventoy's menu, or `F1` on some versions).
  Ventoy copies the whole image into memory (variable `VentoyRamDisk`), and
  the kernel runs from that copy (`vtoyram`). This works when normal mode
  doesn't, but **changes are lost at power-off**, and the screen says so.

The loader prints which it found: `tweakboot: Ventoy image …` or
`tweakboot: booted by Ventoy in memdisk mode`.

If Ventoy's normal mode says "No bootfile found for UEFI", use memdisk mode
for now. That message comes from Ventoy, before TweakKernel runs.

In QEMU, `make qemu` simulates both modes (`scripts/mkventoy.py`). It
splits the image into three out-of-order fragments on a pretend Ventoy
stick, and hands the loader the same parameter block through a test file.
Ventoy itself does not run there.

**Your drives are not written.** The kernel writes only to TweakFS
volumes, which on a PC means the stick's own root. FAT, NTFS and every other partition are opened read-only or not
at all. This is tested: the fifth boot of `make qemu` is a machine whose
NVMe drive has an EFI partition and other data. It boots the stick, and the
drive's SHA-256 is checked to be the same afterwards. The screenshot of the
final report is `build/laptop.png`. Still, this is the first time it meets your hardware,
so have backups, as you would for any experimental OS.

## Writing the stick

**The stick is erased.** Use one with nothing you need (256 MB is enough).

- **Windows:** [Rufus](https://rufus.ie). Choose the stick and the image,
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
3. **Watch the log.** With `tweakos-usb.img` it ends in the TweakOS
   session: type `help`. `vols` lists the volumes (the stick's root is
   marked `(root)`), and files you create under `/Users` stay on the stick.
   To turn the machine off, hold the power button. The root is consistent
   after every command (TweakFS commits each change), so nothing needs
   shutting down.

## What to report

A photo of the final screen is the most useful thing; it summarises the
hardware. Also useful:

- **The lines to look for:**
  - `fb:` (display),
  - `hw: cpu …, memory … MiB`,
  - `storage:` and `vol:` (drives and volumes),
  - `usb:` (USB devices),
  - `ps2:` (PS/2 controller),
  - `gpu:` (graphics, 0.17.0: see below),
  - any `PANIC` or `FAIL`.
- **If the screen stays black or the machine resets,** note how far the log
  got.
- **Known gaps on real hardware:**
  - only NVMe drives are read (no SATA/AHCI yet);
  - one CPU core is used;
  - the timer and interrupts use the legacy PIT and 8259 PIC, which nearly
    every PC still provides;
  - touchpads that aren't USB or PS/2 mice (I2C-HID) are not supported;
  - up to four USB (xHCI) controllers are driven (0.16.8; earlier kernels
    drove only the first, so devices on other ports got no power).

## The GPU survey (0.17.0)

At boot the kernel lists every display controller and what it can safely
read from it. It only reads; the firmware's picture stays on screen. In
the shell (or TweakDesktop's Terminal), `log gpu` shows the lines:

- one line per GPU: PCI address, vendor and device id, power state, and
  its memory BARs;
- **AMD** (for example a Radeon 780M): VRAM size, whether the PSP security
  processor has finished starting, and the IP discovery table. That is one
  line per hardware block with its version (`GC 11.0.1` graphics, `PSP
  13.0.4`, `SMU`, `SDMA0`, `DCN` display, `VCN` video, ...). A driver picks
  its code paths and firmware files by these versions;
- **NVIDIA** (for example an RTX 5050): the chip id and family
  (`Blackwell`), or `powered down` when the firmware has switched it off.
  Its registers are not touched then. On hybrid laptops the firmware
  leaves the NVIDIA GPU powered but with its memory decoding off
  (`memory off`); 0.17.2 turns decoding on just long enough to read the
  two id registers and then turns it off again;
- which GPU the screen is on (the firmware's framebuffer is in its memory
  BAR). On a laptop with both GPUs this says whether the panel is driven by
  the integrated GPU (hybrid mode) or by the NVIDIA one (a "discrete only"
  or MUX setting in the firmware setup).

A photo of `log gpu` is what the GPU driver work starts from.

## NVIDIA bring-up, stage 1 (0.18.0)

First result, an MSI laptop's RTX 5050 Laptop GPU (10de:2d98):
- `PMC_BOOT_42` 0x1b7a1000: chip 0x1b7, GB207;
- 8151 MiB VRAM, all of it visible through BAR1 (8 GiB);
- BAR0 is 64 MiB;
- FSP secure boot complete, and its queues are empty;
- the GSP's registers are locked (`0xbadf4100`), as expected.

`gpu nvidia` claims the NVIDIA GPU, which must not be showing the screen,
as on a hybrid laptop, and prints a read-only report:

- `PMC_BOOT_0` and `PMC_BOOT_42`: the chip id (`0x1b7` is GB207) and family;
- the VRAM size (register `0x1183a4`, MiB);
- `FSP secure boot: complete` (`0xad00bc` = 0xFF). The FSP is the GPU's own
  security processor. It must have finished before anything can be loaded;
- the FSP's command and message queues (all zero before a driver talks to
  it);
- the GSP's mailboxes, its RISC-V core's boot-ROM lockdown and whether the
  core is halted. GSP-RM, NVIDIA's GPU firmware, will run on that core.
  Before the FSP has booted GSP-FMC these registers read `0xbadf41xx`, a
  refused access, which is normal;
- the firmware files on the stick, checked as Linux's nouveau checks
  them:
  - the GSP-FMC image (ELF container, CRCs, GB20x key and signature
    sizes);
  - the bootloader;
  - the GSP-RM ELF (its `.fwimage`, and its `.fwsignature_gb20x`).

Nothing is written to the GPU except turning its memory decoding on, and
the kernel turns that back off when `gpu` exits. The firmware is NVIDIA's
(`scripts/fetch-nvidia-firmware.sh`, licence in `LICENCE.nvidia`). Its
licence allows using it on your own machines. It allows redistributing it
only with operating systems distributed under an OSI-approved open-source
licence. So it goes only into stick images you build for yourself
(TweakDesktop's `usb.sh` with `TWEAKOS_NVIDIA_FIRMWARE`), never into
published ones.

## NVIDIA bring-up, stage 2a (0.18.1)

`gpu nvidia boot` (after the stage 1 report) asks the GPU's FSP to boot
NVIDIA's GSP firmware. It loads about 65 MiB of firmware and tables into
memory the GPU reads, sends the chain-of-trust message, and reports, step
by step:
- the FSP's reply;
- the GSP unlocking (mailbox values);
- for ten seconds, whether GSP-RM writes to its log buffers and status
  queue.

docs/NVIDIA.md has the details.

This writes to the GPU. The worst expected outcome is a GPU that stops
answering until power-off. Afterwards, **power the laptop off completely**
(not restart) before Windows uses the GPU again, so it starts from a clean
reset. Send a photo of the whole output.

## Wired networking (0.19.0)

`net` drives a wired network chip as a program: Intel e1000 (QEMU) or
Realtek RTL8111/8168 (common on laptops and boards). It uses the kernel's
device calls, polls the chip, and runs the smoltcp TCP/IP stack (0BSD).

- `net` prints:
  - the chip and its MAC address;
  - the link (waiting up to 6 s for it);
  - an address from DHCP: address, gateway, DNS server.
- `net dns NAME` does the same, then looks NAME up.
- `net get URL` does the same, then downloads URL:
  - `http://` or `https://`; a bare `host[:port]/path` means http;
  - redirects are followed (up to 5);
  - the status line and the first lines of the body are printed;
  - with `-o FILE`, the whole body is saved to FILE instead (progress
    every MiB).

  For example: `net get https://example.com/`, or
  `net get https://example.com/file.zip -o /Users/me/file.zip`.

  More options:
  - `--dns IP` asks that DNS server instead of DHCP's;
  - `--ca FILE` also trusts the PEM certificates in FILE.

HTTPS is rustls (Apache-2.0/MIT/ISC) with ring's cryptography. Certificates
are checked against Mozilla's root list (webpki-roots, CDLA-Permissive-2.0)
and the kernel's wall clock (the RTC read at boot). So a wrong clock in the
firmware setup shows up as an expired or not-yet-valid certificate. TLS
needs RDRAND or RDSEED (every recent Intel and AMD CPU has them).

Plug in a cable to a router, or to a computer sharing its connection. On
Windows that is Internet Connection Sharing; it hands out 192.168.137.x
addresses. On the Realtek chip, `net` also prints the chip's TxConfig
version bits; send those if the link or DHCP fails.

## Virtual servers and PC BIOS (0.20.0)

The stick image also boots by PC BIOS: on older PCs, and on KVM virtual
servers such as Contabo's. There the disk is virtio-scsi or virtio-blk,
and the network card is virtio-net. docs/VPS.md has the details and the
Contabo steps. On a PC with no DHCP server, `net config --ip A.B.C.D/N
--gw G --dns D` saves a static address.

## Limits of the stick

- **Root size.** It is 192 MiB, whatever the stick's size.
- **USB enclosures.** Sticks that only speak USB Attached SCSI (UAS),
  rather than Bulk-Only, are not used. Most sticks speak Bulk-Only; some
  fast USB-3 SSD enclosures don't.
- **Sector size.** It must be 512 bytes. Nearly every stick has 512-byte
  sectors.
- **Plug in before power-on.** A stick plugged in after boot is
  recognised but not mounted.

## The clock on a laptop that also runs Windows (0.20.0)

Windows keeps the PC's hardware clock in local time; TweakOS reads it as
UTC, so its clock is off by the time zone. Tell TweakOS once, in TweakShell:

    clock zone America/New_York
    clock rtc local

`clock` alone shows the local time, UTC and the setting; `clock zones` lists
the zones TweakOS knows. The setting is saved in `/TweakOS/Config/clock`;
`init` applies it at every boot (`CLOCK_ADJUST`) and the desktop's clock
shows that zone. TweakOS never writes the hardware clock, so Windows' time
is left alone. TweakDesktop's `usb.sh` writes the setting into a stick
image with `TWEAKOS_CLOCK_ZONE=America/New_York TWEAKOS_RTC_LOCAL=1`.

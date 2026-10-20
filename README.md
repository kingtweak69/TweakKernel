# TweakKernel

Freestanding x86_64 kernel for TweakOS. **Milestone 7 (`0.8.0-m7`)** adds
the platform layer drivers need ([docs/M7-REPORT.md](docs/M7-REPORT.md)):
RAM above 4 GiB, PAT and write-combining, the LAPIC/IOAPIC with an APIC
timer, ACPI tables, PCIe enumeration through ECAM, the AMD IOMMU with every
device blocked until claimed, and device handles (syscalls 81–88) through
which a ring-3 driver maps registers, takes MSI-X interrupts and does DMA
that the IOMMU confines. The acceptance run ends with a user-space NVMe
driver reading a disk under QEMU. Milestone 6 (`0.7.0-m6`) ran TweakShell
on the framebuffer. Milestone 5 (`0.6.0-m5` on
`develop/m5`) turns the M4 process/thread/object substrate into a fuller
runtime: growable per-process handle tables, `WAIT_ALL`, mutexes with
abandonment, user APCs with alertable waits, thread suspend/resume and
get/set context, a named object namespace, image sections with per-page
W^X for PE mapping, a file object model with a RAM backend, I/O completion
queues with an async submit path, XSAVE/AVX extended state (with an FXSAVE
fallback), and real SMP primitives with a documented locking architecture.
These primitives are deliberately NT-friendly so the future TweakWin
personality can map onto them cheaply; they are not Win32 and do not by
themselves provide Windows application compatibility. M0–M4 acceptance runs
before M5 acceptance. M4 is frozen at annotated tag `v0.5.0-m4`
(`378bc5480f87e000111afc7da61fdec81a8d9110`); M3 at `v0.4.0-m3`
(`60596d2`).

This is not a Linux fork. It does not use the Linux boot protocol, Multiboot,
glibc, or a POSIX syscall surface. The handoff structure is `TweakHandoff`.
The syscall table is documented in [docs/SYSCALLS.md](docs/SYSCALLS.md).
Future TweakDesktop, TweakShell, and TweakPkg are expected to sit on Tweak-native
handles, not on Linux ABIs. POSIX, if it ever exists, would be a personality
on top of that.

The frozen M0 tag is `v0.1.0-m0` (`83e42f2`). The frozen M1 tag is
`v0.2.0-m1` (`9dac452`). This branch does not move either tag.

## Build

Host tools: a C11 compiler, binutils (`ld`, `objcopy` with either the
`efi-app-x86_64` alias or the underlying `pei-x86-64` target), Python 3, and
GNU make. 32-bit (`-m32`) compiler support for the BIOS loader. QEMU and OVMF
are required only to boot (QEMU's built-in SeaBIOS for the BIOS path).

```sh
make          # build/disk.img: boots from UEFI and from a legacy BIOS (see below)
make test     # host unit tests (M0-M7 production-code harnesses)
make test-sanitize  # every host suite again under ASan + UBSan + LSan
make qemu     # boot under QEMU (OVMF) and require the serial proof
TWEAK_FIRMWARE=bios make qemu   # the same, through legacy BIOS (SeaBIOS)
make check    # test, then qemu
make shell TWEAKSHELL_ELF=…/tweakshell   # build/shell/disk.img: boots into TweakShell
make shell-qemu TWEAKSHELL_ELF=…         # boot it, type a few commands, save screenshots
make clean
```

`make qemu` looks for `qemu-system-x86_64` on `PATH`, then
`/opt/tweak-sys/usr/bin/qemu-system-x86_64`. Firmware is the first of
`OVMF_CODE_4M.fd` / `OVMF_VARS_4M.fd` under `/usr/share/OVMF`,
`/usr/share/ovmf`, or `/opt/tweak-sys/usr/share/OVMF`. Override with `QEMU`,
`OVMF_CODE`, `OVMF_VARS`, and `QEMU_TIMEOUT` (seconds, default 45; M4_OK is
reached after roughly 13-18 s under TCG on the development host).

On a Debian-like machine the packages are `build-essential`, `qemu-system-x86`,
`ovmf`, and `python3`.

## Firmware: UEFI and legacy BIOS

One image boots both ways. `TweakHandoff` is the kernel's only boot
contract, so the kernel does not know or care which loader ran.

- **UEFI** (`boot/uefi`): `EFI/BOOT/BOOTX64.EFI` on the GPT's FAT16 ESP
  reads `EFI/TWEAK/KERNEL.ELF`.
- **Legacy BIOS** (`boot/bios`), for machines and VMs without UEFI
  (Contabo VPSes boot SeaBIOS): stage 1 is the protective MBR's boot code;
  it loads stage 2 from a GPT BIOS boot partition, which also holds the
  raw kernel ELF. Stage 2 enables A20, reads the E820 map, sets the
  largest 32-bit VESA linear-framebuffer mode up to 1920x1200, copies the
  kernel above 1 MiB (unreal mode), then in 32-bit C loads the ELF, builds
  the same page tables, finds the RSDP by scanning the EBDA and BIOS area,
  fills `TweakHandoff` and enters long mode. The disk is read through BIOS
  INT 13h, so any disk the BIOS can boot from works (IDE, AHCI, virtio).

Without a 32-bit VESA mode the BIOS path boots serial-only (`fb` absent),
as UEFI does without GOP.

## What boots

QEMU is q35, 512 MiB, one `qemu64` CPU, no NIC, std VGA, the disk on USB
storage so OVMF can treat it as a removable ESP. Serial is COM1
(`build/serial.log`). Port `0xE9` is mirrored to `build/debugcon.log`.

Acceptance is a serial log that contains the boot jump, the version banner,
the UEFI memory map, the physical / virtual / heap / IDT / timer self-tests,
`task: worker ran`, `M0_OK`, the M1 ring-3 markers, `M2_OK`,
`M3_OK TweakKernel 0.4.0-m3`, `M4_OK TweakKernel 0.5.0-m4`, every M5 stage
marker and `M5_OK TweakKernel 0.6.0-m5`, every M6 stage marker and
`M6_OK TweakKernel 0.7.0-m6`, and that does not contain `PANIC:`
or any failure text. See [docs/ACCEPTANCE.md](docs/ACCEPTANCE.md).

## Layout

```text
boot/uefi/            UEFI application (PE32+), ELF load, page tables, handoff
boot/bios/            legacy BIOS loader: MBR stage 1, stage 2 (real mode + 32-bit C)
kernel/core/          architecture-neutral kernel
kernel/arch/x86_64/   paging, GDT, IDT, context switch, early entry
kernel/platform/pc/   8259 PIC, PIT, COM1, PS/2 keyboard
kernel/platform/uefi/ UEFI memory-type normalizer
include/tweak/        kernel-facing headers
linker/               kernel ELF and EFI ELF scripts
scripts/              ISR generator, disk image, QEMU runner
tests/                host tests (no libc linked into the kernel)
user/                 embedded ring-3 acceptance programs and the native ABI stubs
docs/                 architecture, syscalls, acceptance, reports, driver and Linux-runtime design
```

The bitmap font in `kernel/font/font8x8_basic.h` is public domain
(Daniel Hepper, based on the IBM VGA font).

## Status

M0–M4 are frozen (tags `v0.1.0-m0`, `v0.2.0-m1`, `v0.3.0-m2`, `v0.4.0-m3`,
`v0.5.0-m4`). Reports: [M0](docs/M0-REPORT.md), [M1](docs/M1-REPORT.md),
[M2](docs/M2-REPORT.md), [M3](docs/M3-REPORT.md), [M4](docs/M4-REPORT.md),
[M5](docs/M5-REPORT.md), [M6](docs/M6-REPORT.md). [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) is the
design, [docs/SYSCALLS.md](docs/SYSCALLS.md) the native ABI, and
[docs/ACCEPTANCE.md](docs/ACCEPTANCE.md) the pass bar. M5 is not tagged.

Direction after M6: [docs/DRIVERS.md](docs/DRIVERS.md) (user-space drivers,
PCIe, IOMMU, the GPU plan) and [docs/LINUX-COMPAT.md](docs/LINUX-COMPAT.md)
(what the kernel must provide for the Linux compatibility runtime, and the
rule that dual-boot gaming is never broken).

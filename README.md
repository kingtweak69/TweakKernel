# TweakKernel

Freestanding x86_64 kernel for TweakOS. Milestone 3 (`0.4.0-m3` on
`develop/m3`) hardens anonymous VM, user copies, handle ownership and failure
cleanup on the frozen M2 baseline. M0–M2 acceptance runs before M3 acceptance.
M2 is frozen at annotated tag `v0.3.0-m2`
(`b2337888de5688129890fd36c287b5a447d7185c`).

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
GNU make. QEMU and OVMF are required only to boot.

```sh
make          # build/disk.img  (BOOTX64.EFI + KERNEL.ELF on a GPT/FAT16 ESP)
make test     # host unit tests against the linked kernel ELF
make qemu     # boot under QEMU and require the serial proof
make check    # test, then qemu
make clean
```

`make qemu` looks for `qemu-system-x86_64` on `PATH`, then
`/opt/tweak-sys/usr/bin/qemu-system-x86_64`. Firmware is the first of
`OVMF_CODE_4M.fd` / `OVMF_VARS_4M.fd` under `/usr/share/OVMF`,
`/usr/share/ovmf`, or `/opt/tweak-sys/usr/share/OVMF`. Override with `QEMU`,
`OVMF_CODE`, `OVMF_VARS`, and `QEMU_TIMEOUT` (seconds, default 30).

On a Debian-like machine the packages are `build-essential`, `qemu-system-x86`,
`ovmf`, and `python3`.

## What boots

QEMU is q35, 512 MiB, one `qemu64` CPU, no NIC, std VGA, the disk on USB
storage so OVMF can treat it as a removable ESP. Serial is COM1
(`build/serial.log`). Port `0xE9` is mirrored to `build/debugcon.log`.

Acceptance is a serial log that contains the boot jump, the version banner,
the UEFI memory map, the physical / virtual / heap / IDT / timer self-tests,
`task: worker ran`, `M0_OK`, the M1 ring-3 markers, and `M2_OK`, `M3_OK TweakKernel 0.4.0-m3`, and that
does not contain `PANIC:`.

## Layout

```text
boot/uefi/            UEFI application (PE32+), ELF load, page tables, handoff
kernel/core/          architecture-neutral kernel
kernel/arch/x86_64/   paging, GDT, IDT, context switch, early entry
kernel/platform/pc/   8259 PIC, PIT, COM1
kernel/platform/uefi/ UEFI memory-type normalizer
include/tweak/        kernel-facing headers
linker/               kernel ELF and EFI ELF scripts
scripts/              ISR generator, disk image, QEMU runner
tests/                host tests (no libc linked into the kernel)
docs/                 architecture, acceptance, M0, M1, and M2 reports
```

The bitmap font in `kernel/font/font8x8_basic.h` is public domain
(Daniel Hepper, based on the IBM VGA font).

## Status

M0, M1 and M2 are frozen. See [docs/M0-REPORT.md](docs/M0-REPORT.md) and
[docs/M1-REPORT.md](docs/M1-REPORT.md). M2 evidence is
[docs/M2-REPORT.md](docs/M2-REPORT.md). [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md)
is the design. M3 scope and evidence are in [docs/M3-REPORT.md](docs/M3-REPORT.md). [docs/ACCEPTANCE.md](docs/ACCEPTANCE.md) is the pass bar.

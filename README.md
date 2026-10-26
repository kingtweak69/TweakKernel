# TweakKernel

Freestanding x86_64 kernel for TweakOS. Its process/thread/object
substrate is growing into a fuller runtime: growable per-process handle
tables, `WAIT_ALL`, mutexes with abandonment, user APCs with alertable waits, thread suspend/resume and
get/set context, a named object namespace, image sections with per-page
W^X for PE mapping, a file object model with a RAM backend, I/O completion
queues with an async submit path, XSAVE/AVX extended state (with an FXSAVE
fallback), and real SMP primitives with a documented locking architecture.
It reads NVMe disks (GPT, read-only FAT12/16/32 with long names) and starts
processes directly from Windows PE32+ executables on them: the kernel maps
and relocates the image, sets up the Windows x64 entry state, and can hand
the new process to a user-mode loader image that resolves its imports.
It drives xHCI USB controllers for keyboards and mice (alongside PS/2).
After its boot checks it starts TweakOS Native: a Rust `init` and a session
shell on the framebuffer with the keyboard, built from `native/` on the
`tweak-rt` runtime and loaded from disk as static ELF executables. The native
root is TweakFS ([docs/TWEAKFS.md](docs/TWEAKFS.md)), TweakOS's own
copy-on-write filesystem with atomic, crash-safe commits and free
whole-volume snapshots that can be rolled back to at once, at the next
boot, or automatically when a change (such as an update) leaves the system
unable to finish booting.
These primitives are deliberately NT-friendly so the future TweakWin
personality can map onto them cheaply; they are not Win32 and do not by
themselves provide Windows application compatibility.

This is not a Linux fork. It does not use the Linux boot protocol, Multiboot,
glibc, or a POSIX syscall surface. The handoff structure is `TweakHandoff`.
The syscall table is documented in [docs/SYSCALLS.md](docs/SYSCALLS.md).
Future TweakDesktop, TweakShell, and TweakPkg are expected to sit on Tweak-native
handles, not on Linux ABIs. POSIX, if it ever exists, would be a personality
on top of that.

## Build

Host tools: a C11 compiler, binutils (`ld`, `objcopy` with either the
`efi-app-x86_64` alias or the underlying `pei-x86-64` target), Python 3, and
GNU make. The Windows test images need clang, lld (`lld-link`) and llvm
(`llvm-dlltool`). The native userland needs rustup (`native/rust-toolchain.toml`
pins Rust 1.95.0 with the `x86_64-unknown-none` target). QEMU and OVMF are
required only to boot.

```sh
make          # build/disk.img  (BOOTX64.EFI + KERNEL.ELF on a GPT/FAT16 ESP)
              # build/data.img  (NVMe data disk: FAT32 + FAT16 + the TweakFS root)
make test     # host unit tests (production-code harnesses)
make test-sanitize  # every host suite again under ASan + UBSan + LSan
make qemu     # boot under QEMU, type into the native session, require the serial proof
make check    # test, then qemu
make clean
```

`make qemu` looks for `qemu-system-x86_64` on `PATH`, then
`/opt/tweak-sys/usr/bin/qemu-system-x86_64`. Firmware is the first of
`OVMF_CODE_4M.fd` / `OVMF_VARS_4M.fd` under `/usr/share/OVMF`,
`/usr/share/ovmf`, or `/opt/tweak-sys/usr/share/OVMF`. Override with `QEMU`,
`OVMF_CODE`, `OVMF_VARS`, and `QEMU_TIMEOUT` (seconds, default 45).

On a Debian-like machine the packages are `build-essential`, `qemu-system-x86`,
`ovmf`, `python3`, `clang`, `lld`, and `llvm`.

## What boots

QEMU is q35, 512 MiB, one `qemu64` CPU, no NIC, std VGA, the disk on USB
storage so OVMF can treat it as a removable ESP, and `build/data.img` as a
read-only NVMe namespace. The runner types into the native session through
QEMU's PS/2 keyboard and saves a screenshot to `build/screen.png`. Serial is COM1
(`build/serial.log`). Port `0xE9` is mirrored to `build/debugcon.log`.

Acceptance is a serial log that contains the boot jump, the version banner,
the UEFI memory map, the physical / virtual / heap / IDT / timer self-tests,
`task: worker ran`, the ring-3 markers, every stage's `_OK` marker, and
that does not contain `PANIC:` or any failure text. See [docs/ACCEPTANCE.md](docs/ACCEPTANCE.md).

## Layout

```text
boot/uefi/            UEFI application (PE32+), ELF load, page tables, handoff
kernel/core/          architecture-neutral kernel
kernel/arch/x86_64/   paging, GDT, IDT, context switch, early entry
kernel/platform/pc/   8259 PIC, PIT, COM1, PCI configuration space
kernel/drivers/       NVMe
kernel/platform/uefi/ UEFI memory-type normalizer
include/tweak/        kernel-facing headers
linker/               kernel ELF and EFI ELF scripts
scripts/              ISR generator, disk images, TweakFS tool, QEMU runner and driver
tests/                host tests (no libc linked into the kernel)
user/                 embedded ring-3 acceptance programs and the native ABI stubs
user/pe/              Windows test programs (clang + lld-link) run from the data disk
native/               TweakOS Native userland (Rust no_std): tweak-rt, init, tsh, hello
docs/                 architecture, syscalls, acceptance, reports
```

The bitmap font in `kernel/font/font8x8_basic.h` is public domain
(Daniel Hepper, based on the IBM VGA font).

## Status

Under active development. [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) is the
design, [docs/SYSCALLS.md](docs/SYSCALLS.md) the native ABI, and
[docs/ACCEPTANCE.md](docs/ACCEPTANCE.md) the pass bar. Detailed reports are
in `docs/`.

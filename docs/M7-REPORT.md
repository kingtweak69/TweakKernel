# TweakKernel M7 engineering report

Milestone 7 is the first step toward running Windows programs on
TweakKernel without a translation layer: the kernel reads a real disk and
starts processes directly from Windows PE32+ executables stored on it.
Branch `develop/m7-acceptance`, base `64230ac` (M5 plus README edits).
Version `0.7.0-m7`. ABI version stays 2; syscalls 0–70 keep their numbers
and contracts; M7 appends 71–78.

"No translation layer" here means the x86-64 code inside a `.exe` runs
directly on the CPU in its own TweakKernel process, mapped by the kernel
the way NT maps it. The Windows API that code calls (KERNEL32, USER32,
D3D11, ...) still has to come from user-mode DLLs, exactly as on Windows,
where those DLLs sit on ntdll and ntdll makes the syscalls. M7 provides the
kernel half of that contract. TweakWin's DLLs are the other half.

## 1. Implemented

**PCI and NVMe.** Legacy configuration-space access and a full bus scan
(`kernel/platform/pc/pci.c`). A polled, read-only NVMe 1.x driver
(`kernel/drivers/nvme.c`): controller reset and enable, admin queue,
Identify Namespace, one I/O queue pair, 512-byte LBAs, reads through a DMA
bounce page. BAR0 is mapped uncached into a new kernel MMIO window populated
before any user address space exists.

**Partitions and FAT.** GPT with header and entry-array CRC checks, MBR
fallback, and whole-disk ("superfloppy") volumes (`part.c`). Read-only
FAT12/16/32 with VFAT long names, UTF-8 paths, 8.3 aliases, NT lowercase
flags, ASCII-case-insensitive lookup, either path separator, and a
per-file sequential cursor (`fat.c`). Every FAT partition on every block
device is mounted at boot (`volume.c`).

**Volume files.** `KFile` gains a volume backend beside the M5 RAM backend.
`FS_OPEN` returns an ordinary file handle (READ, QUERY), so `FILE_READ`,
`FILE_QUERY` and `IO_SUBMIT` work unchanged; `FILE_WRITE` is PERM.
`FS_READDIR` enumerates a directory. `VOLUME_INFO` describes a volume.

**PE32+ images.** `pe.c` parses and validates headers field by field
(no struct casts over untrusted bytes), lays an image out, applies DIR64 and
HIGHLOW base relocations, and reports per-page protection. `IMAGE_CREATE`
builds an image section from any file (volume or RAM); `IMAGE_QUERY`
reports base, size, entry, stack sizes, subsystem and whether the image has
imports, TLS, relocations, .NET metadata or delay imports. `IMAGE_MAP`
gives the caller a private copy at the preferred base or a relocated one.
Image pages are a new region kind, `VR_IMAGE`, on which `VM_PROTECT` works.

**Processes from images.** `PROCESS_CREATE_IMAGE` creates a process from an
executable image and an optional loader image, commits a stack of the exe's
reserve size, and starts the first thread with Windows x64 entry
conventions. Without a loader, executables with imports or TLS are refused;
with one, the thread starts in the loader with the exe base in `rcx`.

**Test images.** `user/pe/` holds four Windows programs built by clang and
lld-link (the same toolchain class as MSVC's output, not an ELF wrapped in a
PE header): `Hello World.exe` (no imports; checks its own entry state),
`imports.exe` (imports three KERNEL32 functions), `tkldr.dll` (a minimal
loader that binds them), and `old32.exe` (a real i386 image that must be
refused). `scripts/mkdata.py` builds the GPT/FAT32/FAT16 data disk.

## 2. Verified

**QEMU (`make qemu`).** q35 + OVMF, the data disk on `-device nvme`. Serial
markers in `docs/ACCEPTANCE.md`. The run shows the controller and both
volumes found at boot; file reads and directory listings matching
`mkdata.py`'s generators; the 32-bit image refused; `Hello World.exe`
mapped at 0x140000000 and again relocated, with the relocated self-pointer
correct; `Hello World.exe` running as a process, printing from inside the
PE, exiting 0x77; `imports.exe` refused without a loader and then run
through `tkldr.dll`, exiting 0x78 through the imported `ExitProcess`; and
every reap balanced (held = freed pages) with the M7 accounting at zero.
All M0–M5 markers still pass unchanged.

**Host (`make test`, `make test-sanitize`).** `tests/test_m7.c`, 407
checks, also under ASan, UBSan and LSan. It covers the parsers on the real
artefacts and corrupted copies (25 malformed-header cases; stripped,
malformed, out-of-image and unknown-type relocations; 20 000 random PE
header mutants; GPT header and entry CRC damage; MBR and superfloppy
layouts; FAT cluster loops, out-of-range links, free clusters in a chain,
short chains, out-of-volume directory entries; device errors at each stage;
400 random FAT metadata mutants). It also covers the production syscall
layer over the same disk as a RAM block device: rights, argument checks, pool
exhaustion, a read refused before any device I/O when the buffer is bad,
an I/O error reported as IO, the initial thread's registers and stack
alignment, page protections in the new address space, and allocation failure
at every step of IMAGE_CREATE, IMAGE_MAP and PROCESS_CREATE_IMAGE with exact
frame accounting. The existing M3, M4 and M5 suites pass unchanged
(70, 55, 473, 711 and 147 checks).

**Reasoned only.** The NVMe driver against real hardware (only QEMU's
controller has run it); behaviour with namespaces other than 512-byte LBAs
(refused at probe); BARs that need the ECAM-only extended configuration
space (none in the tested set).

## 3. Limitations, in the order a real game hits them

1. **The Windows API.** The kernel resolves no imports and builds no
   PEB/TEB. Real programs start through a loader image; a real one is
   TweakWin's ntdll ported onto these syscalls (its `backend/kb_tweakkernel.c`
   already targets the M4/M5 ABI).
2. **Memory cost.** Images are read in full at IMAGE_CREATE and copied in
   full per process: no demand paging, no copy-on-write. SizeOfImage is
   capped at 256 MiB and section pools are still fixed (16 sections).
3. **Storage.** Read-only FAT only; no exFAT or NTFS (where most game
   libraries live), no AHCI or USB storage, no writes (no save games).
   NVMe is polled with one command in flight.
4. **CPU and time.** One CPU, non-preemptible kernel, 100 Hz PIT. SMP, the
   APIC timer and a TSC/HPET clock are the M6 plan.
5. **32-bit.** PE32 images are refused (NOTSUP), as is any 32-bit code.
6. **Devices.** No GPU, input, audio or network drivers yet.
7. **Security.** No per-user or per-file access control: any process can
   read any file on any volume.

## 4. Next steps toward running games

- Port TweakWin's runtime to TweakKernel: `kb_tweakkernel.c` plus a loader
  image built from TweakWin's ntdll that uses `PROCESS_CREATE_IMAGE`,
  `IMAGE_MAP` for DLLs, and `FS_OPEN` for files.
- Demand-paged, copy-on-write image sections backed by the volume file
  (the frames become a page cache instead of a full copy).
- exFAT and NTFS (read-only first), then write support.
- Interrupt-driven NVMe with deeper queues, once the APIC exists.
- Then the M6 SMP work, input, a display interface, and GPU drivers.

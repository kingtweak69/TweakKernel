# M0 acceptance

From a clean checkout of this repository:

1. `make` produces `build/disk.img` with `\EFI\BOOT\BOOTX64.EFI` and
   `\EFI\TWEAK\KERNEL.ELF`.
2. `make test` reports zero failures.
3. `make qemu` boots that image on x86_64 UEFI and exits 0 only when
   `build/serial.log` contains every marker below and does not contain
   `PANIC:`.

Required serial markers, in the order the runner checks them:

| Marker | What it proves |
|---|---|
| `tweakboot: jump` | UEFI loader left boot services and transferred to the kernel entry |
| `TweakKernel 0.1.0-m0` | Kernel banner, version, and architecture string |
| `handoff: magic ok` | `TweakHandoff` magic and protocol version matched |
| `uefi-mem:` | Physical memory map was copied into the handoff and printed |
| `pmm: self-test ok` | Allocate, free, and reallocate one physical page |
| `vmm: self-test ok` | Map a page, read it through the HHDM, check text W and data W, unmap |
| `heap: self-test ok` | Kernel heap allocate/free over mapped pages |
| `idt: self-test ok` | Software interrupt `int 0xF0` entered the stub and returned |
| `timer: self-test ok` | PIT IRQ0 advanced the tick counter at least three times |
| `task: worker ran` | A second kernel task ran on a switched stack and returned |
| `M0_OK` | Idle loop reached after the worker exited |

QEMU is expected to be stopped by the runner timeout after the idle `hlt`
loop. Exit status 124 from `timeout` is success when the markers match.
A missing marker or a panic line is failure.

Host tests cover the handoff magic, virtual-address split, UEFI descriptor
stride, physical allocator, heap, and the linked ELF program headers
(higher-half entry, load address `0x200000`, text not writable). They do not
replace the QEMU boot.

Out of scope for this bar: SMP, user mode, a syscall ABI, filesystems,
networking, USB, audio, GPU acceleration, ACPI interpretation, and any
POSIX personality.

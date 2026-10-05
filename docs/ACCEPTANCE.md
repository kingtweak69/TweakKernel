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
| `TweakKernel 0.2.0-m1` | Kernel banner, version, and architecture string |
| `handoff: magic ok` | `TweakHandoff` magic and protocol version matched |
| `uefi-mem:` | Physical memory map was copied into the handoff and printed |
| `pmm: self-test ok` | Allocate, free, and reallocate one physical page |
| `vmm: self-test ok` | Map a page, read it through the HHDM, check text W and data W, unmap |
| `heap: self-test ok` | Kernel heap allocate/free over mapped pages |
| `idt: self-test ok` | Software interrupt `int 0xF0` entered the stub and returned |
| `timer: self-test ok` | PIT IRQ0 advanced the tick counter at least three times |
| `task: worker ran` | A second kernel task ran on a switched stack and returned |
| `M0_OK` | Idle loop reached after the worker exited |

QEMU is expected to be stopped by the runner timeout after the system is
idle in `tweak-init`. Exit status 124 from `timeout` is success when the
markers match. A missing marker or a panic line is failure.

The M0 version string in the banner is now `TweakKernel 0.2.0-m1`. `M0_OK`
is still required. It is printed before any user process starts.

## M1 acceptance

`make qemu` also requires:

| Marker | What it proves |
|---|---|
| `user: ring3` | A timer frame saved a ring-3 CS (`0x3B`) |
| `syscall: pid=1` | `tweak-init` entered the Tweak syscall path |
| `syscall: pid=2` | `m1-worker` entered it too |
| `sched: preempt` | The PIT switched user processes without a yield |
| `proc: exit` | One process exited through `TWEAK_SYS_EXIT` |
| `proc: fault` | A user fault was contained |
| `vec=6` | `m1-ud` took `#UD` and the kernel continued |
| `ud: enter` | That program ran in user mode before the opcode fault |
| `init: mapped` | Init mapped anonymous memory through a handle and wrote it |
| `M1_OK TweakKernel 0.2.0-m1` | Printed only after ring 3, two syscall entries, a preempt, `#PF`, `#UD`, init's map and handle, the rejected handle, the unknown syscall, clean exits from `tweak-init` and `m1-worker`, and every test process is dead or faulted |

`fault: leaked`, `ud: leaked`, and `init: invalid accepted` must not appear.
`M1_OK` must come after `vec=6`, `init: mapped`, `id=4 -> -5`, `id=99 -> -1`,
both clean exits, and the page fault. The kernel then halts.

Host tests cover non-canonical spans, W^X, the SYSRET resume predicate,
contained vectors versus NMI and double fault, generational handles (stale
id, other table, kernel pointer), scheduler rejection of two `RUNNING` slots,
map rollback when the handle is not installed, and ELF rejection of `ET_DYN`,
overlap, write+execute, and a non-executable entry. They do not replace the
QEMU markers. M1 is not frozen.


Host tests cover the handoff magic, virtual-address split, UEFI descriptor
stride, physical allocator, heap, and the linked ELF program headers
(higher-half entry, load address `0x200000`, text not writable). They do not
replace the QEMU boot.

Out of scope for this bar: SMP, user mode, a syscall ABI, filesystems,
networking, USB, audio, GPU acceleration, ACPI interpretation, and any
POSIX personality.

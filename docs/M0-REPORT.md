# M0 report

Recorded from a QEMU boot of `build/disk.img` on 4 October 2026.
`make test` reported `24 passed, 0 failed`. `make qemu` printed
`M0 acceptance passed` and the serial log ended in

```text
K
TweakKernel 0.1.0-m0 x86_64
build: nogit 2026-10-04T19:40:23Z
...
pmm: self-test ok free-pages=129167
vmm: self-test ok hhdm=0xffff800000000000
heap: self-test ok committed=16384
idt: self-test ok vector=0xF0
timer: self-test ok ticks=4 source=pit
task: worker ran id=2 name=m0-worker
task: idle resumed count=2
M0_OK TweakKernel 0.1.0-m0 idle ticks=7
```

There was no `PANIC:` line. The full COM1 text, with the firmware clear-screen
sequences removed, is [m0-serial.txt](m0-serial.txt). `build: nogit` means the
header was generated before this directory had a git commit. The date is the
first time `build/tweak_build.h` was written; Make does not refresh it unless
that file is removed.

Machine: q35, 512 MiB, one qemu64 CPU (CPUID `AuthenticAMD` family 15 model
107), OVMF EDK II revision 65536, GOP framebuffer 1280x800 BGR at
`0xC0000000`. The loader reported 127 memory regions and
`0x1F930000` usable bytes. Kernel physical range
`0x200000`–`0x22F000`, entry `0xFFFFFFFF80000000`, PML4 `0x1E509000`.
The RSDP at `0x1F77D014` was printed and not parsed.

## Implemented and tested

These ran inside QEMU on the acceptance boot, or in the host tests, or both.

| Piece | Evidence |
|---|---|
| UEFI load of `BOOTX64.EFI` from a GPT FAT16 ESP | OVMF `BdsDxe: starting Boot0001`, then loader banner |
| ELF load at `0x200000`, jump to the higher-half entry | `tweakboot: jump`, then `K` from `boot.S` on COM1 |
| Version and build banner | `TweakKernel 0.1.0-m0` |
| `TweakHandoff` v1 check | `handoff: magic ok` |
| UEFI memory map, firmware stride | 127 regions printed; host test uses a 48-byte descriptor |
| Physical page allocator | `pmm: self-test ok`, 129167 free pages; host test rejects low 1 MiB |
| Page tables, HHDM, map/unmap | `vmm: self-test ok`; text PTE not writable, data PTE writable |
| Kernel heap | `heap: self-test ok committed=16384`; host test over a fixed buffer |
| GDT, IDT, interrupt return | `gdt: loaded`, `idt: self-test ok vector=0xF0` |
| PIT tick at ~100 Hz through the 8259 | `timer: self-test ok ticks=4 source=pit`, later idle ticks=7 |
| One kernel task besides idle | `task: worker ran id=2 name=m0-worker`, then idle resumed |
| Stable idle | `M0_OK` and the CPU stays in `hlt` until QEMU is timed out |
| Panic diagnostics | Code path prints message, site, task, ticks, control registers, and a frame-pointer trace. Not taken on the acceptance boot |
| Host ELF contract | Entry in the higher half, physical load `0x200000`, text not marked writable |

## Temporary, and labeled as such

| Choice | Why it is not finished |
|---|---|
| Identity map of the first 4 GiB | Keeps physical pointers from the handoff valid. It is not the long-term map |
| No NX | `EFER.NXE` is off. Data is still executable. Text is only non-writable |
| Unmap does not free page-table pages | The leaf PTE is cleared. Intermediate tables stay allocated |
| PIC plus PIT | Enough to count ticks. No local APIC, no IOAPIC, no preemption |
| Cooperative tasks, cap 8 | One voluntary yield. The worker exits. Idle does not schedule it again |
| `int 0xF0` | A bring-up probe. Not a system-call ABI |
| One-byte PE reloc anchor | Stops OVMF rejecting a zero `SizeOfBlock`. Not a real relocation table. The loader is PIC and this firmware accepted it |
| COM1 duplication before `ExitBootServices` | OVMF also prints `ConOut` on COM1. After exit, lines appear once |
| Bitmap capped at 4 GiB | Frames above that are outside the allocator |
| RSDP stored, ACPI not read | Address only |

## Not implemented

No stubs are standing in for these. They are absent.

- User mode, syscall/sysret, and the Tweak capability/handle API
- SMP, preemption, and a scheduler beyond the yield in `kmain`
- APIC, HPET, PCI enumeration, a real ACPI parser
- Filesystems, networking, USB, audio, GPU acceleration
- POSIX or Linux personalities, and Linux boot protocols
- Reclamation of page-table pages, W^X, and kernel page-fault recovery that continues instead of panicking

## Files

The tree that produced the boot is the `tweakkernel` sources: bootloader,
kernel core, x86_64 architecture, PC platform, UEFI memory classifier,
linker scripts, `Makefile`, `scripts/qemu.sh`, `scripts/mkimage.py`,
`scripts/gen_isr.py`, and `tests/`. Build products stay in `build/` and are
not source.

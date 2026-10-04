# TweakKernel architecture (M0)

TweakKernel is a freestanding C11 kernel with a small amount of GNU assembler.
The compiler may supply freestanding headers (`stdint.h`, `stdarg.h`). There
is no libc. `memcpy` / `memset` live in `kernel/core/compiler_rt.c` and are
linked only into the kernel and the bootloader, not into the host tests.

Public interfaces are Tweak-native. `TweakHandoff` is the only boot contract.
It is not Linux `boot_params` and not Multiboot. Later userland APIs are
expected to be capability-style handles. This milestone does not export a
syscall ABI at all.

## Layers

```text
kernel/core          memory, heap, tasks, timer count, panic, console, printf
kernel/arch/x86_64   CPU, page tables, GDT/IDT, stacks, context switch
kernel/platform/pc   COM1, 8259, PIT
kernel/platform/uefi classification of firmware memory types
boot/uefi            firmware application that builds the handoff and jumps
```

Core code calls `arch_*` and does not touch ports. Platform code may use
`arch_outb` / `arch_inb`. The bootloader is a separate EFI image; it does not
link the kernel.

## Boot path

`BOOTX64.EFI` is an EFI application (PE32+ subsystem 10). It is produced by
linking a position-independent ELF (`-shared -Bsymbolic`) with
`linker/elf_x86_64_efi.lds`, then `scripts/elf2efi.sh` converts it with
`objcopy`. The helper uses `efi-app-x86_64` when binutils exposes that alias
and otherwise uses `pei-x86-64 --subsystem=10`; Debian binutils 2.47 needs the
latter path. Direct `ld -m i386pep` images were rejected by OVMF.

The relocation directory is a one-byte anchor. An 8-byte zero block is an
`IMAGE_BASE_RELOCATION` with `SizeOfBlock == 0`, and this OVMF returns
Load Error for that. The loader is built `-fPIC`; PC-relative fixups are
resolved at link time. That is enough for the firmware that booted M0. It is
not a general PE relocation writer.

The loader:

1. Prints its banner on COM1 (38400 8N1) and the UEFI console.
2. Opens `\EFI\TWEAK\KERNEL.ELF` from the boot volume.
3. Checks ELF64, ET_EXEC, x86_64, and loads each `PT_LOAD` at its physical
   address. The kernel virtual address is `0xFFFFFFFF80000000`. The physical
   load address is `0x200000`.
4. Builds a page table: identity map of the first 4 GiB with 2 MiB pages,
   plus the higher-half kernel image with 4 KiB pages taken from the ELF
   segments (text not writable, data writable).
5. Fills a `TweakHandoff` (magic `TWKBOOT1`, version 1): memory map,
   reserves for the kernel image, page tables, handoff, and framebuffer,
   GOP framebuffer if present, and the ACPI RSDP address if the configuration
   table has it.
6. Calls `ExitBootServices`, then jumps to the ELF entry with `rdi` holding
   the physical handoff pointer (System V).

After `ExitBootServices` the loader stops calling UEFI console output.
OVMF mirrors `ConOut` onto COM1, so lines printed both ways are duplicated
in `serial.log` until that point. `debugcon.log` (port `0xE9`) is one copy.

`kernel/arch/x86_64/boot.S` clears BSS, writes `K` to COM1, switches to the
kernel stack, and calls `kmain`. Frame pointers stay on
(`-fno-omit-frame-pointer`). The red zone is off (`-mno-red-zone`). Interrupt
C code is built with `-mgeneral-regs-only`.

## Address space

Chosen for this kernel, not copied from Linux.

| Region | Base | Slot | Notes |
|---|---|---|---|
| Identity | `0` .. 4 GiB | low PML4 | Kept in M0 so firmware pointers still work |
| HHDM | `0xFFFF800000000000` | PML4[256] | 4 GiB, 2 MiB pages, writable |
| Heap window | `0xFFFF808000000000` | PML4[257] | 64 MiB virtual; pages mapped on demand |
| Kernel image | `0xFFFFFFFF80000000` | PML4[511], PDPT[510] | Small code model |

`TWEAK_VMM_NX` is defined and unused. `EFER.NXE` is not set, so bit 63 would
be reserved. Text PTEs are not writable. Data PTEs are still executable.
That is a real limitation, not a finished W^X implementation.

`arch_unmap4k` clears the leaf PTE and invalidates it. It does not free the
page-table pages that were allocated to create the mapping.

## Physical memory

UEFI descriptors are walked with the firmware `desc_size` (often 48, not 40).
Classification:

| EFI type | Tweak kind |
|---|---|
| Conventional, boot-services code/data | usable (reclaimed after ExitBootServices) |
| Loader code/data | reserved (kernel, tables, handoff) |
| Runtime code/data | firmware |
| ACPI reclaim / NVS | their own kinds |
| MMIO | mmio |
| reserved, unusable, pal, persistent, unknown | reserved or unusable |

The physical allocator is a bitmap, one bit per 4 KiB frame, capped at 4 GiB.
Page 0 is never a successful allocation: the low 1 MiB is reserved, and a
zero return means failure. First-fit starts from a hint. The M0 self-test
allocates a page, frees it, and checks that the same page comes back.

## Heap

Boundary-tag freelist inside a virtual arena. Growth asks the core `heap_grow`
callback, which allocates a physical page and maps it at the next heap
address. Host tests run the same allocator over a 1 MiB buffer with no grow
callback.

## Interrupts and time

GDT: null, 64-bit code `0x08`, data `0x10`, TSS `0x18` with IST1 for the
double-fault stack. IDT: 256 interrupt gates. Vector 8 uses IST1. Stubs are
generated by `scripts/gen_isr.py`. Error-code vectors are 8, 10, 11, 12, 13,
14, 17, 21, 29, and 30. The common stub aligns the stack, calls
`isr_dispatch`, and `iretq`.

The legacy PIC is remapped to vectors 32 and 40 and fully masked. The PIT
channel 0 is programmed to about 100 Hz and IRQ0 is unmasked. The handler
increments a counter and sends EOI. It does not preempt. There is no APIC
driver and no HPET.

`int 0xF0` is a bring-up probe, not a syscall instruction and not a stable
ABI. Other exceptions print the frame and CR2, then panic.

## Tasks

Cooperative, single CPU, at most eight tasks. `arch_switch` saves
`rbx`, `rbp`, and `r12`–`r15`. A new stack is forged so the first switch
returns into `task_entry_asm`, which enables interrupts, aligns the stack,
calls the entry in `r12`, then `task_exit`. The boot thread is the idle task.
M0 spawns `m0-worker`, yields once, requires the worker to have incremented
a flag, then `hlt`s with interrupts enabled. The worker does not run again.
There is no time slice.

## Panic

`panic_at` clears interrupts, refuses to re-enter, and prints the message,
file and line, current task name and id, tick count, CR0/CR2/CR3/CR4, the
last interrupt frame if one was captured, and up to eight frame-pointer
return addresses. Then it halts.

## What is deliberately absent

No user mode, no syscall/sysret, no capability handles yet, no SMP, no
ACPI parser (the RSDP physical address is stored and printed), no PCI scan,
no filesystem, no network, no USB stack, no GPU driver beyond the GOP
framebuffer handed off by firmware, no POSIX, no Linux binary compatibility.
The framebuffer console uses the public-domain 8x8 font and is a diagnostic,
not a desktop.

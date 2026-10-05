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

`TWEAK_VMM_NX` is defined. M0 left `EFER.NXE` clear, so the bit would have
been reserved and was not set in kernel PTEs. M1 sets `EFER.NXE` before user
mappings. Kernel data is still executable. User segments without `PF_X` are
mapped with NX. Text PTEs are not writable.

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
increments a counter and sends EOI. M0 does not preempt. M1, once processes
are active, may switch on the way out of that interrupt if the saved CS has
RPL 3 and another process is runnable. There is no APIC driver and no HPET.

`int 0xF0` is a bring-up probe, not a syscall instruction and not a stable
ABI. Other exceptions print the frame and CR2, then panic.

## Tasks

Cooperative, single CPU, at most eight tasks. `arch_switch` saves
`rbx`, `rbp`, and `r12`–`r15`. A new stack is forged so the first switch
returns into `task_entry_asm`, which enables interrupts, aligns the stack,
calls the entry in `r12`, then `task_exit`. The boot thread is the idle task.
M0 spawns `m0-worker`, yields once, requires the worker to have incremented
a flag, then reaches `M0_OK`. M1 continues from that point into user mode
instead of halting. The M0 worker does not run again. Kernel tasks are not
the user process scheduler.

## Panic

`panic_at` clears interrupts, refuses to re-enter, and prints the message,
file and line, current task name and id, tick count, CR0/CR2/CR3/CR4, the
last interrupt frame if one was captured, and up to eight frame-pointer
return addresses. Then it halts.

## What M0 left out, and what M1 added

M0 had no user mode and no syscall ABI. M1 adds both without turning the
kernel tasks above into processes. The M0 cooperative tasks still run to
`M0_OK` first.

M1 user mode, all x86_64:

- GDT slots `0x28` / `0x30` / `0x38`. `0x30` is user data and `0x38` is 64-bit
  user code. Selectors seen from ring 3 are `0x33` and `0x3B`.
- `STAR`, `LSTAR`, and `SFMASK` are programmed. `SYSCALL` enters
  `syscall_entry`. The same-process return is `SYSRET` when the resume RIP is
  a canonical user address, CS is `0x3B`, and RFLAGS has no IOPL, NT, RF, VM,
  VIF, or VIP. Otherwise the kernel returns with `IRETQ` before privilege
  drops. A switched process always uses `IRETQ`. Both paths share one
  `InterruptFrame`.
- `GS` bases: user base 0, kernel base `g_arch_gs` (`kernel_rsp` at offset 0,
  saved user `rsp` at offset 16). `swapgs` runs on syscall entry and on the
  way back to user. Interrupt return does not swap `GS`.
- TSS `RSP0` is the top of the current process kernel stack.

Each process (`kernel/core/process.c`) has a pid, state, name, CR3, user
entry, kernel stack, saved frame, exit status, a 16-slot handle table, and a
bump cursor for `TWEAK_SYS_MAP`. States are unused, ready, running, dead, and
fault. `sched_pick` is the pure round-robin used by the timer path. It never
selects unused, dead, or faulted slots, and it refuses a table with two
`RUNNING` slots or an unknown state.

Address spaces: `arch_user_pml4_new` allocates a PML4 and copies kernel
entries 256–511 with the user bit clear. The low identity map is not copied,
so user virtual addresses are not aliases of physical memory. The framebuffer
is rebound through the HHDM before the first `CR3` switch, because the
identity map is gone from user address spaces. Page-table walks after
`arch_paging_use_hhdm` use the HHDM, which stays mapped.

User image window is `0x400000` up to the user stack at `0x800000`.
`TWEAK_SYS_MAP` pages live in `0xA00000`–`0xC00000`. Pointers passed to
`TWEAK_SYS_DEBUG` must pass `user_span_ok` and a walk of every page. Each
level of that walk must be present and user, and a write needs the writable
bit at every level. User mappings reject write+execute. Non-executable user
pages, including the stack and anonymous maps, carry NX. After `EFER.NXE` is
set, writable leaves in the kernel half (HHDM, heap, kernel data) are marked
NX. Kernel text stays executable. The low identity map is left as M0 mapped it.

Faults: vectors 6 (`#UD`), 13 (`#GP`), and 14 (`#PF`) with CS RPL 3 mark that
process faulted, log it, and resume someone else. NMI, double fault, and
machine check are not contained. The same vectors in ring 0 still panic. The
fault program stores to `0x1000`. `m1-ud` executes `ud2` after a debug write.

Preemption is the PIT interrupt while the saved frame is ring 3. It is not a
yield. The first switches in the M1 boot happen at the user entry RIP, before
those programs have made a syscall. `TWEAK_SYS_YIELD` exists and is not what
the acceptance boot uses to switch.

Handles are process-local. The id is `(generation << 8) | slot`. Slot is
1..16 and generation starts at 1. Close bumps the generation, so a stale id
fails, as does id 0, a negative id, the wrong type, or the same id in another
process table. The kernel does not return a kernel pointer. `TWEAK_SYS_HANDLE`
returns the user virtual base of a map handle. `TWEAK_SYS_MAP` does not move
the cursor or keep a handle unless every page was allocated. A failed attempt
unmaps those pages and returns them to the physical allocator.

User programs are freestanding ELF64 `ET_EXEC` images linked at `0x400000`,
embedded by `scripts/embed_user.py`, and checked by `userelf_validate` before
any mapping. `ET_DYN`, `PT_INTERP`, `PT_DYNAMIC`, overlapping loads,
write+execute, kernel virtual addresses, and an entry that is not inside an
executable `PT_LOAD` are rejected. There is no dynamic linker.

Still absent after M1, and still absent after M2: filesystem, storage drivers,
networking, USB, audio, GPU, GUI, POSIX, Linux ABI, SMP, and an APIC. The
identity map in the kernel CR3 is still executable. Single core only.

M1 is frozen at tag `v0.2.0-m1` (`9dac452`). M2 does not move that tag.

## What M2 adds

M2 is a small native process runtime on the M1 isolation rules. The version
string is `0.3.0-m2`. It is not tagged.

- `kernel/core/process.c` creates up to eight processes. Boot still starts
  `tweak-init`, `m1-worker`, `m1-fault`, and `m1-ud`. It also starts
  `m2-parent`, which may spawn the embedded images `m2-child` and `m2-hold`.
- Spawn returns a process handle with the wait right. The parent can pass one
  of its port handles. The child receives a send-only duplicate and reads it
  with `TWEAK_SYS_INHERIT`. Handle tables stay process-local.
- Exit and contained `#PF`, `#UD`, and `#GP` call the same teardown. The user
  half of the page tables (PML4 slots 0..255) is freed, including leaves and
  the intermediate tables. Kernel slots 256..511 are not freed. The kernel
  stack is a heap allocation, so it is freed only after the CPU has switched
  to another stack. Handles are closed. A port's last reference frees the queue.
- A spawned child is counted. Destroy must free exactly the pages charged to
  that process (leaf pages plus page-table pages). Four balanced spawn/exit
  cycles are required before `M2_OK`. A mismatch sets a leak and suppresses
  the marker.
- `TWEAK_SYS_ANON` and `TWEAK_SYS_UNMAP` share the M1 map window. Unmap frees
  leaves and requires the write right. Page-table pages from that mapping are
  reclaimed when the process dies.
- `kernel/core/port.c` is a fixed kernel queue: 8 ports, 4 messages, 64 bytes.
  Send copies from the sender and either wakes a blocked receiver or leaves
  the bytes queued. It does not block. Receive copies into the receiver only
  in that receiver's address space.
- The scheduler states are unused, ready, running, dead, fault, blocked, and
  zombie. `sched_pick` still returns only ready or running. Sleep, receive,
  and wait are blocked. A dead child with a live parent is a zombie until
  wait. The parent link is the parent's pid, not only the slot index. If the
  parent exits or faults first, live children are detached and zombie children
  are cleared, so a reused slot cannot inherit them. A detached child is
  reaped when it exits. The idle path halts with interrupts enabled when
  someone is blocked and nobody is runnable, so a timer tick can wake a
  sleeper. `M1_OK` does not halt. `M2_OK` is printed only after `M1_OK` and
  after the orphan test reuses the child's slot, and the kernel then halts
  if nothing remains runnable.
- Handle flags are capability rights (read, write, send, receive, wait), not
  page-table bits. A missing right returns `TWEAK_ERR_PERM` (-6). A full port
  returns `TWEAK_ERR_AGAIN` (-7).

`M2_OK TweakKernel 0.3.0-m2` requires the M1 marker, a real sleep of the
requested ticks, an anonymous map that unmapped cleanly, a rejected spawn
name, a send/receive of `ping` between the two user processes, a send-only
receive denied with `PERM`, a child exit status of 42 collected by wait, a
stale second wait, four balanced reaps, and a clean parent exit. No
filesystem, device, or second CPU was added to reach that.



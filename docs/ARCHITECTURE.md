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
| HHDM | `0xFFFF800000000000` | PML4[256] | 4 GiB, 2 MiB pages, writable; RAM above it is added at boot |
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

RAM above 4 GiB (up to 256 GiB) joins after paging is up: `vmm_high_ram` maps
it in the HHDM and gives it to a second bitmap. `pmm_alloc_any` prefers it and
serves program memory, sections and the file cache; `pmm_alloc` and
`pmm_alloc_contig` stay below 4 GiB for drivers, page tables and the heap.
A native program's writable pages that are all zero (.bss) take a frame at
their first write.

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
string is `0.3.0-m2`. It is tagged `v0.3.0-m2` (`b233788`).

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



## M3: address-space and ownership hardening

This section supersedes the historical M0–M2 descriptions where stated.
The frozen M2 commit is `b2337888de5688129890fd36c287b5a447d7185c`, annotated
`v0.3.0-m2`. M3 is a focused increment, not a new scheduler or a compatibility
personality. It keeps one execution context per process, one CPU, eight
process slots, sixteen handles per process, and the existing native ABI 2.
Multiple user threads, shared mappings, TLS and fault delivery are next-stage
work; this milestone does not claim to provide a complete TweakWin substrate.

### Serialization and wait ownership

User syscall entry masks interrupts; interrupt gates do the same. Kernel
execution is non-preemptible. Creation, mapping validation/copy, handle
mutation, queue mutation, block publication, and wake completion execute in
that exclusion window. There are no SMP locks and no SMP safety claim.
Adding a CPU or preemptible kernel requires per-address-space, handle-table,
port and scheduler synchronization, with a documented acquisition order.
No sleeping operation may hold one of those future locks.

An empty receive retains its process-local port handle, hence a reference to
the queue, for the entire wait. Destruction cannot race that receiver: another
process cannot close its handle and there is only one thread in that address
space. The receiver's kernel stack owns its saved frame and pending copy.
Wake changes BLOCKED to READY once; subsequent send/timer scans skip it.
Process wait records both slot and pid. Sleep uses unsigned elapsed ticks,
which remains correct across counter wrap for its bounded 1000-tick duration.
The idle handoff is a single architecture operation (`sti; hlt; cli`), so a
wakeup cannot land in a function-return gap between enabling interrupts and
halting. Timer scans remain bounded by eight slots.

### Anonymous ownership and permissions

Live map handles are the allocation ownership registry. A bounded first-fit
search over at most sixteen handles chooses a free contiguous range in the
existing 2 MiB anonymous window. Unmap/close releases leaf frames and the
handle, so its range can be reused and newly allocated pages are zeroed.
Intermediate tables remain charged until address-space destruction, as in M2.
Partially built tables on allocation failure also remain charged, reachable,
and reclaimed on exit; no unowned leaf or handle is published.

User page-table allocation now fails rather than panicking on exhaustion.
A null root is rejected before loading an image. Mapping never replaces a
present leaf and never upgrades a supervisor-only parent to user-accessible.
Protection validates the entire map before changing any leaf, enforces W^X,
and invalidates local translations. The new immutable MANAGE capability
allows an owner to change its map's permissions independently of the original
WRITE capability. No map duplication or transfer is provided, so no alias can
remain writable while the same user frame is executable.

The architecture seam `arch_page_pointer`/`arch_invalidate_page` contains
hardware memory access. Host paging tests link alternate implementations of
these functions and the physical allocator; they execute the production
page-table code. Runtime objects never link test stubs or conditional test
branches. TLB behavior and actual page protection are tested separately in QEMU.

### User memory boundary

All syscall copies, including delayed receive delivery, use `copy_from_user`
or `copy_to_user`. They require the named address space to be current, validate
the entire nonempty canonical range and every page-table level, and only then
copy bytes. A failed validation writes zero bytes. Stable mappings are
provided by the UP exclusion window, not by a fault-recovery handler. This
contract must be revisited before introducing multiple runnable threads per
address space or kernel preemption.

### Lifetime and execution

CLOSE releases a map, a port reference, or a unique child-observation handle.
Closing a live child handle detaches the child; closing a zombie reaps its
record. Process exit still destroys the user address space, closes all owned
handles, and defers its currently executing kernel stack. Deferred-stack
capacity failure is an internal invariant failure rather than a silent leak.
The final halted acceptance context necessarily retains the stack it is using;
all earlier deferred stacks are reclaimed after switching away.

DUP_PORT only copies a subset of existing rights and owns a checked reference.
The port reference count is bounded at 256 (above the present 8×16 handle
bound, including transient ownership during installation). Failed duplicate
installation releases its temporary reference. Last-reference destruction
clears queued data. Port ids remain private slot indexes; user authority comes
only from generational handles, never those indexes. Generations retire at
exhaustion instead of wrapping.

Synchronous user-caused exceptions, including divide error and device-not-
available, terminate the process through the common cleanup path. NMI, double
fault, machine check, and kernel faults remain fatal. User FP/SIMD execution
is explicitly disabled with CR0.TS until per-execution-context FP state exists;
it raises contained #NM instead of sharing registers between processes.
The compiler continues to use general registers only. Interrupt entry clears
DF before calling C while retaining the user's saved flags in the frame.

### Acceptance versus runtime

The embedded boot workload remains an acceptance harness. M0/M1/M2 evidence
is preserved. M3 starts after M2 and emits its marker only after the M3 parent
exits successfully, all process records are empty, and page accounting has
balanced. A workload that ends without satisfying acceptance logs
`acceptance: incomplete` and halts without a success marker; ordinary process
failure is not an internal kernel panic. No new filesystem, desktop, Linux,
POSIX, Win32, NT, or PE-loader policy is part of this increment.


## M4: processes, threads and the native object substrate

This section supersedes the M1–M3 descriptions where they conflict. The
version string is `0.5.0-m4`; M3 is frozen at `v0.4.0-m3` (`60596d2`). The
kernel is still one CPU with a non-preemptible kernel. The design goal is
general-purpose primitives that are deliberately friendly to NT semantics so
the TweakWin personality needs little translation; nothing here is Win32.

### Process != thread

`include/tweak/kproc.h` defines the two records. A **Process** owns the
address space (CR3 and the VM region table), identity (PID), the handle
table, the parent link, the page charge, the exit state and the process-wide
user exception entry. A **Thread** owns its TID, scheduling state, saved user
frame, 16 KiB kernel stack, 512-byte FXSAVE image, FS and GS bases, wait
blocks, pending receive delivery, exit state and its in-exception flag. All
threads of a process share its address space and its handle table.

Bounds: 8 process records, 32 thread records, 16 live threads per process,
16 handles per process (unchanged, pinned by the M3 acceptance program).
PIDs are 1..0x3FFFFFFF and TIDs 0x40000000..0x7FFFFFFF: disjoint, monotonic,
never reissued within a boot, and both fit a Windows 32-bit DWORD id.
Exhaustion fails creation with NOMEM; it never wraps.

Each new process gets one initial thread at the image entry with the M1
stack (`0x7F0000`–`0x800000`). Further threads come from THREAD_CREATE with
a user-supplied entry, stack, argument (in `rdi`) and optional FS/GS bases.
Creation validates every address as canonical lower-half (entry nonzero,
stack 8-byte aligned), reserves a handle slot first, and unwinds completely
on any failure (kernel stack, process reference, thread record).

### References and lifetime

Every waitable/shareable object starts with a `KObject` header
(`include/tweak/kobject.h`): type, bounded reference count, FIFO wait queue,
and an ops table (destroy, signaled, consume). References are held by:

| Holder | Object |
|---|---|
| a handle | the object it names (ports keep their M2 slot index and own a port reference) |
| a blocked wait | every object it waits on, one reference per wait block |
| a thread record | its process |
| "alive" state | a running thread and a live process hold one reference on themselves |

The last unref calls `destroy`. A process or thread record that has
terminated stays readable (exit status, signaled state) until its last
handle, waiter or thread reference is gone; then the slot is freed. This
replaces M2's zombie bookkeeping with identical observable behaviour: a
parent's handle keeps a dead child as a "zombie" until WAIT or CLOSE, a
detached child is reclaimed on exit, and the M2 slot-reuse markers still hold.

### Termination and teardown order

`THREAD_EXIT` ends only the caller unless it is the last live thread, in which
case the process exits with that status. `EXIT` (syscall 2) and
`PROCESS_TERMINATE` end the whole process. An unhandled contained user fault
also ends the whole process (status -1, reason FAULT, detail = vector).

`process_kill` runs one atomic step on the UP kernel:

1. LIVE → DYING; record status, reason, detail.
2. Every thread of the process: cancel its wait (unlink blocks, drop their
   references), mark DEAD, free its kernel stack (the caller's own stack is
   deferred until the CPU has left it), scrub its FP image and TLS bases,
   drop hardware FP/TLS ownership, signal joiners, drop the alive reference.
   The causing thread records the real reason; the others record KILLED.
3. Unmap every section view without freeing section frames.
4. Destroy the user address space (private frames and page tables) and check
   the page charge exactly (the M2 balance rule).
5. Detach children; close every handle, dropping their references.
6. DEAD; signal waiters on the process; drop the alive reference.

No thread of the process is runnable after step 2, so nothing executes in an
address space whose teardown has begun. Memory and handles are released
exactly once (step 3–5). Blocked threads cannot survive: their waits are
cancelled in step 2. `include/tweak/kproc.h` and `kernel/core/process.c`
carry the same order in comments.

### Scheduler and kernel stacks

Scheduling unit is the thread. `sched_pick` (unchanged, host tested) does
round-robin over the 32 thread records. Switching is still "return a
different saved frame": syscall and interrupt entry save the user frame at
the top of the current thread's kernel stack, so a blocked thread's kernel
state is exactly that frame plus its `ThreadWait`. A thread killed while it
is the current one has its stack deferred and reclaimed on the next kernel
entry from another stack. The idle path is unchanged (`sti; hlt; cli`).

### FP/SIMD

`kernel/arch/x86_64/fpu.c`. CPUID must report FPU, FXSR, SSE and SSE2 (the
x86_64 baseline) or boot panics with an explicit message before any user
code runs. CR0: EM and TS clear, MP and NE set (`#MF` rather than IRQ13).
CR4: OSFXSR and OSXMMEXCPT set; OSXSAVE, FSGSBASE and PKE explicitly cleared,
whatever the firmware left. Only x87+SSE state therefore exists in ring 3;
AVX/XSAVE instructions raise a contained `#UD`. Enabling AVX later requires
XSAVE areas sized from CPUID leaf 0xD; FXSAVE was chosen because it covers
all enabled state with a fixed 512-byte image and no XCR0 policy.

The switch is eager and simple: the kernel is built general-registers-only,
so user FP state stays live in the CPU while in the kernel. When the
scheduler adopts a thread other than the current hardware owner, it
`FXSAVE64`s the owner (if still alive) and `FXRSTOR64`s the next thread.
Before every restore it executes `fnclex; emms; fildl <const>` so AMD's
FXRSTOR, which skips FIP/FDP/FOP, cannot expose the previous thread's x87
pointers. New threads start from a fixed image (FCW 0x37F, MXCSR 0x1F80, all
registers zero). A terminated thread's image is zeroed and it stops being the
hardware owner, so its live registers are never saved or reused.

The M3 `m3-fp` workload, which asserted that FP faulted with `#NM`, now
asserts that an unmasked x87 divide-by-zero raises a contained `#MF`. (QEMU
TCG does not raise `#XM` for unmasked SSE exceptions, so `#MF` is the
reproducible FP exception.)

### TLS and the GS base

Both FS and GS bases are per-thread. FS is the conventional native/libc TLS
register; GS is what Windows x64 code uses for the TEB (`gs:[0x30]`). The
kernel stores both, never interprets them and never places a TEB: TweakWin
reserves and fills a TEB wherever it wants and passes its address as the GS
base at THREAD_CREATE (so the thread never runs without it) or later with
TLS_SET. Values must be canonical lower-half addresses; a kernel address is
rejected before any `wrmsr`, so no TLS base can point into kernel space.

M3 executed SWAPGS only on SYSCALL; interrupts from ring 3 ran with the user
GS base active, which only worked because user GS was always 0. M4 makes the
rule uniform: every kernel entry from ring 3 (SYSCALL and all IDT vectors,
tested on the saved CS) executes SWAPGS and every return to ring 3 swaps
back, keyed on the CS of the frame actually being resumed. Kernel C code
therefore always runs with `GS_BASE = &g_arch_gs`, and the current thread's
user GS base is always in `IA32_KERNEL_GS_BASE`. The switch writes
`FS_BASE`/`KERNEL_GS_BASE` for the incoming thread and reads both back for
the outgoing one, because user code can still zero its base with a selector
load (CR4.FSGSBASE is clear, so WRFSBASE/WRGSBASE do not exist).

### Waits

Blocking is object-based. A thread waits on up to 64 objects
(`TWEAK_WAIT_MAX`), each through a `WaitBlock` that is linked FIFO on the
object and owns a reference to it. Signalling follows the NT dispatcher
model: `kobj_signal` satisfies waiters in FIFO order while the object is
still signaled, calling `consume` once per satisfied wait (auto-reset events
reset, semaphores decrement), so a wake is never lost and never spurious on
UP, and an object with waiters is never left signaled. Completion unlinks
every block of the woken thread, drops their references and writes the
result into its saved frame.

| Object | Signaled when | Consumed by a wait |
|---|---|---|
| process | DEAD | no |
| thread | DEAD | no |
| event (manual) | set | no |
| event (auto) | set | yes, reset |
| semaphore | count > 0 | yes, count-- |
| port | a message is queued | no (RECV dequeues itself) |

Timeouts are elapsed ticks from the start of the wait (wrap-safe unsigned
difference). Sleep is a wait with no objects. Legacy RECV and WAIT are now
waits with kind-specific completion: RECV dequeues into the thread's kernel
buffer at signal time and copies to user memory when the thread is next
adopted (revalidating the destination); WAIT returns the child's status and
consumes the parent's handle. Thread or process termination cancels a wait;
an object being waited on can never be destroyed. Wait-all, mutexes
(ownership/abandonment) and alertable waits are deferred.

**M3 assumption fixed:** a blocked RECV previously relied on "only one thread
per address space" to keep its port alive. A sibling thread can now close the
handle, so every blocked wait owns its own reference (host-tested).

### Handles and rights

Handles remain process-local `(generation << 8) | slot` ids over 16 slots.
Entries now carry an object pointer. New types: THREAD 4, EVENT 5,
SEMAPHORE 6, SECTION 7. New rights: SIGNAL 64, EXEC 128, QUERY 256
(READ 1, WRITE 2, SEND 4, RECV 8, WAIT 16, MANAGE 32 unchanged). Rights are
immutable per handle. HANDLE_DUP copies any object handle with a nonzero
subset of its rights into the caller or into a target process named by a
handle with MANAGE; amplification is PERM, a stale source is BADH, and a full
target table is NOMEM with the temporary reference released (no partial
install). MAP entries are unique owners of address ranges and are not
duplicable. SPAWN's process handle now also carries QUERY and MANAGE.

### Virtual memory

`kernel/core/vm.c`. Each process has a base-sorted table of up to 64
regions. FIXED regions cover the legacy image+stack window
(`0x400000`–`0x800000`) and the legacy MAP/ANON window
(`0xA00000`–`0xC00000`), whose M1–M3 semantics are unchanged.

* **Reserve** a page-aligned range anywhere in `[0x10000, 0x7FFFFFFF0000)`
  (exact base, or bottom-up first fit from `0x10000000`), up to 64 GiB.
  Nothing is allocated.
* **Commit** (≤ 16 MiB per call) allocates zero-filled frames for
  uncommitted pages of one private reservation; already committed pages keep
  their contents and protection. Failure rolls back exactly the pages added.
* **Decommit** frees frames and keeps the reservation; **release** frees the
  whole reservation. Both walk sparse ranges by skipping absent page-table
  levels, so a huge reservation costs nothing to release.
* **Protect** is page-granular inside one private region, validates every
  page before changing any (all-or-nothing) and returns the old protection
  of the first page. **Query** reports state, protection, type and the run
  of identical pages.

Protections are READ, READ|WRITE, READ|EXEC (EXEC implies READ on x86) or
NONE. W+X is always rejected. A committed NONE page is a present leaf with
U=0, W=0, NX=1: user access faults, kernel copies reject it, teardown frees
it. To make that possible, user-half intermediate tables are now always
created user/writable (the leaf decides access); an existing supervisor
parent is still never upgraded.

Intermediate page tables remain charged to the process until exit, as in M3.

### Sections

A Section is a kernel-owned, refcounted set of zero-filled frames (up to
4 MiB) allocated at creation. SECTION_MAP maps all or part of it with a
per-view protection, which requires the matching handle rights (READ, WRITE,
EXEC). Views hold section references, so frames outlive handles while mapped
and are freed exactly once when the last handle and view are gone. W^X is
enforced on the object, not just the PTE: a section can never be mapped
writable in one view while executable in another, in any process. View
leaves are not charged to the mapping process and teardown unmaps them
without freeing. Partial protection changes of views and image (PE) section
semantics are deferred.

### User exception delivery

A process may register one exception entry (EXC_HANDLER). On a contained
ring-3 fault the kernel writes a fixed-width `TweakExceptionRecord`
(vector, error code, CR2 for `#PF`, full GPR context) below the faulting
stack's red zone, plus a zero return slot, and resumes the thread at the
entry with `rdi` = record and RFLAGS 0x202. EXC_RETURN either terminates the
process or resumes from the (possibly edited) record: RIP must be a nonzero
canonical user address, RSP canonical user, CS/SS are forced to user
selectors, RFLAGS is reduced to user-owned bits with IF set, and the return
is forced through IRETQ so RCX/R11 are restored. A fault while the thread is
already in its handler, or a record that cannot be written, terminates the
process: there is no recursion. Kernel faults remain fatal. Full SEH
(unwinding, vectored handler chains, first/second chance) belongs to TweakWin.

### Named objects (deferred design)

M4 does not add a kernel namespace. The intended design: an optional,
bounded name (≤ 64 bytes, fixed charset) attached to an object at creation in
a per-session directory object; lookup by name returns a new handle with
rights checked against a per-object access mask; names hold no reference
(the name disappears with the last object reference, matching NT's
non-permanent objects); collisions fail creation unless an explicit
open-if-exists flag is given. Until then TweakWin can implement
`\BaseNamedObjects` in user space over handle duplication.

### GDT hardening: no ring-3 compatibility mode

The M1 GDT left a present DPL3 32-bit code descriptor at index 5 (selector
`0x2B`), the SYSRET compatibility-mode CS base implied by `STAR[63:48]=0x28`.
Because SYSRET forges its own CS/SS hidden state, that descriptor's contents
were never used by SYSRET, but being present and DPL3 it let ring 3 far-return
into `0x2B` and enter compatibility mode, where an AMD `SYSCALL` dispatches
through `IA32_CSTAR` (unprogrammed) rather than the 64-bit `LSTAR` stub —
reaching the kernel with no SWAPGS and the user stack still live. M4 leaves
index 5 NULL (a far transfer to `0x2B` now faults at CPL 3 and is contained)
and programs CSTAR to a reject stub as defense in depth. The only remaining
DPL3 code descriptor is the 64-bit index 7, so compatibility mode is
unreachable from ring 3. 32-bit user mode is out of scope and is rejected,
not deferred. Details and evidence are in docs/M4-REPORT.md §1a/§4a.

### Concurrency and the M5 locking architecture

The kernel still runs on one CPU with interrupts masked in kernel code
(except across `arch_idle_wait`), so there is no contention yet and no lock
is required for correctness today. M5 makes the concurrency model explicit
and lays the groundwork so SMP can be added structure by structure in M6
without redesigning it. `tweak_cpu_count()` returns 1 and no AP is started.

**Real primitives.** `include/tweak/spinlock.h` provides a test-and-set
`TweakSpinlock` (acquire/release barriers, `pause` spin) and atomic u32
counter/CAS helpers, all built on the compiler's LOCK-prefixed atomics (no
libatomic needed for aligned words; plain ops plus a barrier on UP). These
are not placebo: the only one wired in so far guards genuinely shared state.

**First use — the object reference count.** A `KObject`'s `refs` is the one
field already shared across address spaces: a handle or a blocked wait in
another process holds a counted reference. `kobj_ref` (bounded CAS loop),
`kobj_unref` (atomic decrement, destroy on the 0 transition) and the
`kobj_signal` pin are now atomic, so cross-process reference counting is
already SMP-correct and the last-reference destroy still runs exactly once.
Everything else below remains protected by "one CPU, interrupts masked"
until its lock is introduced.

**Ownership and the lock that will protect each structure.** Audit of the
mutable shared state, the lock that will cover it under SMP, and its scope:

| Structure | Lock (M6) | Scope |
|---|---|---|
| thread table, run state, `g_cur` | `LOCK_SCHED` (per run queue or global) | pick/adopt/block/unblock, state transitions |
| a dispatcher object's wait queue + `signaled`/`consume` | `LOCK_DISPATCH` (per object) | `kobj_signal`, wait link/unlink, consume; held across the whole wait-all evaluation |
| `KObject.refs` | lock-free (atomic) | reference count only |
| process/thread records, PID/TID allocation | `LOCK_SCHED` | create/terminate/reap, `nthreads` |
| a process handle table | `LOCK_HANDLES` (per process) | lookup/install/close/grow |
| a process VM region table + its page tables | `LOCK_AS` (per address space) | reserve/commit/decommit/protect/map; TLB shootdown before freeing or reducing |
| section pool, per-section view/W^X counters, `g_section_pages` | `LOCK_OBJPOOL` | create/destroy, map/unmap view accounting |
| event/semaphore/mutex/file/completion/port pools | `LOCK_OBJPOOL` | slot allocation and free |
| mutex owner + recursion + owned list | `LOCK_DISPATCH` (the mutex) + owner thread | acquire/release/abandon |
| APC queue, suspend count | `LOCK_SCHED` (the target thread) | queue/deliver/flush, suspend/resume |
| named namespace table | `LOCK_NAMESPACE` (global) | insert/lookup/forget |
| completion queue ring | `LOCK_DISPATCH` (the queue) | post/dequeue |

**Lock ordering (acquire in this order; release in reverse).** A deadlock-free
hierarchy, outermost first:

```
LOCK_SCHED  >  LOCK_AS  >  LOCK_HANDLES  >  LOCK_OBJPOOL  >  LOCK_NAMESPACE  >  LOCK_DISPATCH
```

Rules that keep it acyclic: `destroy` runs with no dispatcher lock held (the
last `kobj_unref` may free an object, which must not nest another object's
lock); a wait-all takes each object's `LOCK_DISPATCH` in ascending object
address and releases them together, so two wait-alls can never deadlock;
cross-process handle duplication takes the source and target
`LOCK_HANDLES` in ascending process-slot order; `process_kill` takes
`LOCK_SCHED` first, then the target `LOCK_AS`, and performs the TLB shootdown
before any frame is freed. Allocation that can block or call the PMM/heap is
done outside `LOCK_OBJPOOL` wherever a slot can be reserved first.

**What SMP still needs (M6).** Per-CPU state (`include/tweak/percpu.h`):
each CPU gets its own GS block so SWAPGS reaches per-CPU data, its own TSS
and double-fault/IST stacks, its own FP/TLS owner and deferred-kstack list,
and either a per-CPU run queue or a shared one under `LOCK_SCHED`. AP
bring-up (LAPIC discovery, the trampoline, `IA32_APIC_BASE`, per-CPU
`arch_syscall_init`), cross-CPU thread stop for `process_kill`/terminate
(an IPI), and TLB shootdown (an IPI with a generation count) are all M6.
User copies will need either fault-recoverable copy routines or `LOCK_AS`
held across them. Holding a spinlock across `sti; hlt` in the idle path is
forbidden under SMP and will become a release/re-acquire then. None of this
is faked in M5: the primitives exist, the one safe use is wired, and the
rest is documented, not stubbed.

### Acceptance harness

The boot workload logic moved out of `process.c` into
`kernel/core/accept.c` (hooks only; no semantics). It preserves every M0–M3
marker string and starts `m4-parent` after `M3_OK`. `M4_OK` is printed by the
kernel only after `m4-parent` exits 0 and no process, thread, event,
semaphore, section or port remains, section frames are zero, every process
freed exactly the pages it held, and free pages plus heap pages equal their
value before M4 (the heap may grow; it never shrinks).

## M7: storage and Windows images

Version `0.7.0-m7`. M7 gives the kernel a disk, a filesystem and the ability
to start a process from a Windows PE32+ executable on that disk. It is
numbered after the branch (`develop/m7-acceptance`); the SMP work planned as
M6 above is still planned and M7 does not depend on it. Everything stays
UP and non-preemptible.

### Layers

```text
kernel/platform/pc/pci.c   legacy 0xCF8/0xCFC config access, bus scan, BARs
kernel/drivers/nvme.c      NVMe 1.x controller, polled, read-only -> BlockDev
kernel/core/part.c         GPT (header + entry CRCs) / MBR / whole-disk scan
kernel/core/fat.c          FAT12/16/32 read-only, VFAT long names
kernel/core/volume.c       block-device registry, volume table (mounted at boot)
kernel/core/io.c           KFile gains a VOLUME backend beside the RAM one
kernel/core/pe.c           PE32+ parse/validate, layout, base relocation
kernel/core/image.c        image section from a file (IMAGE_CREATE)
kernel/core/vm.c           VR_IMAGE regions: private relocated copies
kernel/core/process.c      proc_create_image: exe (+ loader) + stack + thread
```

`pe.c`, `part.c` and `fat.c` are pure: they see only a read callback and a
page callback, so the host suite runs them on byte arrays, corrupted copies
and fuzzed input with the sanitizers on.

### Device access

The NVMe driver maps BAR0 into a new uncached kernel window
(`TWEAK_MMIO_BASE`, PML4[258], PCD|PWT, NX). It is populated during boot,
before the first user PML4 copies the kernel half, so every address space
sees it. One admin and one I/O queue pair, 16 entries each, completion by
phase-bit polling with INTx masked; each command moves at most 8 sectors
through one 4 KiB DMA bounce page (PRP1 only). The device can only reach
frames the driver allocated for it. The 64-bit BAR may sit above 4 GiB
(QEMU places it at 0xC0_0000_0000); only DMA buffers must be in the
physical allocator's range.

A syscall that reads a volume file polls the device inside the syscall with
interrupts masked, so a slow or hung device stalls the CPU for up to the
polling budget. That is acceptable for one CPU and boot-time-sized data; the
fix is interrupt-driven completion (MSI-X), which needs the APIC work.

### Filesystem semantics

Paths are relative to one volume; `\` and `/` both separate; matching is
ASCII-case-insensitive against the long name or the 8.3 alias, as Windows
does on FAT. The driver checks every on-disk number before use: cluster
links must stay inside the volume, a free or bad cluster inside a chain is
corruption, a chain shorter than its file size is corruption, directories
are bounded at 65 536 entries, and BPB fields must agree with the partition.
A cluster loop inside a file is bounded by the file size (it yields wrong
data, never a hang). Each open file keeps its FAT node and a sequential-read
cursor, so streaming reads cost one FAT step per cluster.

### Images and processes

`IMAGE_CREATE` reads up to 64 KiB of headers, validates them (`pe.h`), and
copies headers and each section's file bytes into a fresh image section at
the image's preferred base. Those frames are never mapped writable and never
relocated, so the section is a pristine, shareable copy.

`IMAGE_MAP` gives each mapping private frames: it copies the pristine pages,
applies base relocations if the base differs, then maps each page with its
section's protection (headers R, gaps unmapped). The region is `VR_IMAGE`:
its frames are charged to and freed with the process like private memory,
`VM_PROTECT` works on it (W^X still holds), and only `IMAGE_UNMAP` removes
it. There is no copy-on-write, so two processes running the same exe each
pay for every page; that is the main memory cost of this design and the
first optimisation once CoW exists.

`PROCESS_CREATE_IMAGE` builds an empty address space (`proc_alloc`), maps the
exe and an optional loader image, commits the stack, and starts one thread
with Windows x64 entry conventions. With a loader the thread starts in the
loader with the exe base in `rcx`. This is where TweakWin's ntdll plugs in:
the kernel provides the process, the mapped images and the entry state; the
loader builds the PEB/TEB, resolves imports, runs TLS callbacks and DllMain,
and calls the entry point. `user/pe/tkldr.dll` is a 100-line stand-in that
binds three KERNEL32 functions to prove the path.

### What M7 does not do

No writes to any disk; no exFAT/NTFS; no AHCI/USB storage (the boot disk is
still read only by firmware); no demand paging (an image is read completely
at IMAGE_CREATE and copied completely at IMAGE_MAP); no copy-on-write or
shared image pages; no per-file access control; no 32-bit (WoW64) images;
no import, TLS, SEH or .NET processing in the kernel; NVMe polled with a
queue depth of one.

## M8: TweakOS Native bring-up

Version `0.8.0-m8`. M8 is the first time TweakOS userland runs on
TweakKernel: after the boot checks the kernel starts a native `init`, which
starts a session shell on the framebuffer with the keyboard. It adds four
kernel facilities and a Rust userland in `native/`.

### Kernel

```text
kernel/core/elfexe.c        static ELF64 executables (ET_EXEC, static PIE)
kernel/core/process.c       proc_create_elf, startup block (args, env, handles)
kernel/core/pipe.c          pipes with two waitable ends
kernel/core/input.c         keyboard event queue (HID usages)
kernel/platform/pc/ps2.c    i8042 keyboard on IRQ1 (+ ps2_set1.c decoder)
kernel/core/display.c       framebuffer ownership (VR_DEVICE mapping)
kernel/core/native.c        starts TweakOS/System/init after the checks
```

Native programs and PE images share one mapping path
(`vm_place_image` + `vm_install_image`): choose a 64 KiB-aligned base, fill
private frames, relocate, then map each page with its own protection as one
`VR_IMAGE` region. The kernel never interprets dynamic linking: a native
executable is one static image, as rustc's `x86_64-unknown-none` produces.

Handles are how a process gets anything: a child receives only what its
parent passes in `TweakSpawn.handles` (stdin/stdout/stderr by convention),
never an ambient console. The keyboard and display are the exceptions for
now: any process may open them, and the display has a single owner. That
is acceptable while init and the session are the only programs that use
them; a session-scoped capability for both is the next step once there is
more than one session.

The kernel console yields the framebuffer to its owner and keeps logging to
serial. The UEFI GOP byte-order naming was wrong in `fbcon.c` (RGB means red
in the low byte); M8 fixes both the console and the user-visible format.

### Userland (`native/`)

A Cargo workspace for `x86_64-unknown-none`, pinned to Rust 1.95.0:

- **`tweak-rt`**: the native runtime. Entry (`entry!`), a heap over one
  1 GiB reservation committed in 1 MiB steps, raw syscalls, errors, owned
  handles, waits, files and directories, `Command`/`Child` for native
  programs, `Image` for Windows executables, pipes, stdout/stderr through
  inherited handles (falling back to the serial log), the keyboard with a US
  layout, and the framebuffer. It is TweakKernel's own ABI, not POSIX.
- **`init`**: lists volumes, runs a spawn/pipe/exit-code self-test with
  `hello`, then starts `tsh` and restarts it (three attempts).
- **`tsh`**: the bring-up session. A 160×50 text console (8×16 cells from
  the kernel's public-domain 8×8 font), line editing, quoting, and commands
  for volumes, directories, files and running native or Windows programs.
  Every console line is mirrored to serial as `tsh| ...` for headless tests.
- **`hello`**: prints its arguments and environment; exits with argc.

`make` builds the workspace and places the binaries in the FAT32 volume at
`TweakOS/System/` (with `tkldr.dll` for Windows programs with imports).

### Gaps that remain before TweakOS Native is usable

The root is still the FAT32 volume and read-only; the chosen native root
filesystem, TweakFS, is the next milestone (with writes, so packages and
settings can persist). After that: TweakShell's portable crates behind a
TweakKernel backend in place of `tsh`'s console; a TweakPkg core on
`tweak-rt`; per-session capabilities for the keyboard and display; a USB
keyboard (xHCI) for real hardware; and SMP.

## M9: TweakFS, the native root

Version `0.9.0-m9`. TweakOS Native now boots from its own filesystem and
can write to it.

```text
kernel/core/tfs.c          TweakFS v1 (copy-on-write, atomic commits, fsck)
kernel/core/volume.c       FAT and TweakFS volumes; TweakFS found by GPT type
kernel/core/io.c           KFile FILE_TFS backend: read, write, resize
kernel/drivers/nvme.c      + Write and Flush commands, write-protect detection
kernel/platform/pc/rtc.c   CMOS clock -> kernel/core/clock.c wall time
scripts/tweakfs.py         mkfs / check / ls / cat, an independent implementation
```

The design and the on-disk format are in [TWEAKFS.md](TWEAKFS.md). The main
choices were copy-on-write over journaling, so snapshots (TweakOS's rollback)
can be added without a format change, and one transaction per call, so every
call is atomic and durable when it returns. The price is write
amplification: a small write rewrites the data block, its pointer blocks, the
inode-table blocks above it and a bitmap block, then the superblock, with two
flushes. That is fine for system files and settings and slow for bulk
writes; batching several calls into one commit is the next performance step.

`init` and `tsh` read the root volume from `TWEAKOS_ROOT` (set by the
kernel), and paths without a volume prefix resolve there. The native root
holds `TweakOS/System` (programs), `TweakOS/Config` and `Users`. The Windows
test fixtures stay on the FAT32 volume.

## M10: TweakFS snapshots and rollback

Version `0.10.0-m10`. TweakFS becomes version 2: whole-volume snapshots
that can be rolled back to immediately or at the next boot. This is the
mechanism TweakOS's update safety rests on: take a snapshot before a
change, and if the system doesn't come back, the next boot undoes it before
anything runs.

The design follows from the M9 format. Every committed tree is already
immutable, so a snapshot only has to keep one tree's blocks from being
freed. Rather than reference counts or per-block birth times, TweakFS keeps
one held map (a bitmap of blocks any snapshot can reach). Freeing checks it.
Snapshot deletion, the only operation that has to work out what became
unreferenced, walks the live tree and the remaining snapshots in memory.
That is O(used blocks) per delete. It is simple to verify, and fsck checks
the same invariant from scratch.

```text
kernel/core/tfs.c          v2: held map, snapshot table, create/list/delete/rollback/schedule, fsck of every snapshot
kernel/core/volume.c       scheduled rollback applied (and logged) at mount
kernel/core/syscall.c      FS_SNAPSHOT_CREATE/LIST/DELETE/ROLLBACK (92-95)
native/tweak-rt/src/fs.rs  snapshots(), create_snapshot(), delete_snapshot(), rollback(), rollback_at_boot()
native/tsh                 snap [N:] [list | create | delete | rollback [--boot] | cancel]
scripts/tweakfs.py         v2 check, snaps, ls/cat --snap
scripts/qemu.sh            two boots of the same disk
```

The free list of a transaction is now hashed, since rollback and delete
release many blocks in one transaction.

## M11: boot trials

Version `0.11.0-m11`. Snapshots become automatic recovery: before a risky
change, userland names a fallback snapshot and the number of boots the
change may take to prove itself. The kernel counts every boot while
mounting, before anything runs. A boot that hangs, panics or loses power
counts the same as one that fails cleanly. If no boot confirms in time, the
next mount rolls back. Confirming is the session's job: `tsh` confirms once
it is up with a keyboard, since a usable session is what "the boot worked"
means for TweakOS Native today. A package manager would arm a trial right
after installing, so a bad update undoes itself without the user doing
anything.

The trial lives in two superblock fields (fallback id, boots left). It needs
no new structures, and every change to it is an ordinary atomic commit.

## M12: USB keyboards and mice

Version `0.12.0-m12`. Most PCs have no PS/2 port, and games need a mouse.
TweakKernel now drives the xHCI USB controller and supports keyboards and
mice in boot protocol on its root ports.

```text
kernel/drivers/xhci.c     controller handoff, reset, rings, port reset, slots, control and interrupt transfers
kernel/core/hid.c         configuration descriptor parsing, keyboard/mouse boot reports -> input events
kernel/core/input.c       + the pointer queue (INPUT_OPEN 1)
kernel/platform/pc/pci.c  + pci_map_bar: one MMIO window allocator for all drivers
kernel/core/timer.c       + a tick hook (the xHCI event ring is drained every 10 ms)
```

The driver is polled like the NVMe one: commands run synchronously at boot,
and afterwards the timer tick drains the event ring, hands each report to
the HID decoder and queues the transfer again. That keeps it independent of
interrupt routing (no MSI or IOAPIC yet) at the cost of up to 10 ms of
input latency. The HID decoder is pure code, so it is tested on the host
with real and hostile descriptors; the controller logic is tested in QEMU.

Not yet (after M13): report-protocol HID (gaming mice with more buttons,
absolute tablets, gamepads), USB 3 hubs, interrupts, and USB storage.

## M13: USB hubs and hot-plug

Version `0.13.0-m13`. On real PCs keyboards are often behind a hub, and
people plug things in after boot. The xHCI driver now does both.

All device work after the controller reset runs from the timer tick, which
must never wait, so it is organised as **jobs**: "root port N changed" (from
port status change events) and "port P of hub H changed" (from the hub's
status-change endpoint). One job runs at a time. Each is a small coroutine:
it submits a command or control transfer, records where it stopped, and
resumes when the event ring delivers the completion. Every wait has a 2 s
deadline. Both job kinds end in the same enumeration, which also handles
route strings, transaction translators (low and full speed behind a high-speed
hub) and hub slot contexts. A disconnect releases a keyboard's held keys,
then disables the slots of the device and everything behind it, leaves
first, and returns their pages. Boot-time devices go through the same path:
`xhci_init` queues a job per root port and `xhci_settle` waits for the queue
to drain before init starts. A control endpoint halted by a refused
optional request is reset and moved past it.

## M14: a terminal-hosted session

Version `0.14.0-m14`. For TweakShell to run on TweakKernel, the session
shell has to work inside a terminal instead of owning the screen:

- `tsh --stdio` reads bytes from its inherited stdin pipe and writes UTF-8
  text with ANSI sequences (true colour, backspace, clear) to its stdout
  pipe. There is no terminal driver, so line editing and echo stay in tsh:
  Enter is CR or CRLF, DEL/BS erase, 0x03 interrupts the running program
  (bytes typed while it runs are kept), 0x04 on an empty line ends the
  session, escape sequences are skipped. Its log mirror is tagged
  `tsh-stdio|`.
- init starts the program named in `TweakOS/Config/session` (first line:
  a program in the system directory or a path, then arguments) instead of
  `tsh`, and its self-test runs `tsh --stdio` over pipes.


## M15: wall-clock time

Version `0.15.0-m15`. The kernel already read the RTC at boot for TweakFS
timestamps (`clock_now`, in seconds). M15 makes that reading available to
programs, in nanoseconds, through `CLOCK_WALL` (97). C libraries on TweakOS
Native (TweakWin's tlibc) need it for `CLOCK_REALTIME` and `time()`, and
Windows programs need it for `GetSystemTime`. tweak-rt has
`time::wall_ns()` and `time::utc()`. tsh has `date`, and init logs the time
at start.

M15 also raises the thread limits, which were sized for the first
milestones and are too small for a C library's threads or a Windows
program's: 64 threads per process (`PROC_THREAD_MAX`, was 16) and 128 in
the system (`THREAD_CAP`, was 32). The scheduler's table check
(`sched_check`) now takes up to `SCHED_SLOTS_MAX` (256) slots, and a static
assertion keeps `THREAD_CAP` within it.

## M16: TweakOS on a USB stick

Version `0.16.0-m16`. TweakOS Native can run from a USB stick on a PC that
has other systems on its own drives. Nothing is installed and those drives
are only read.

- **USB mass storage** (`kernel/drivers/xhci.c`, `kernel/core/usbstor.c`):
  - **Enumeration.** The xHCI enumeration job recognises a Bulk-Only
    Transport interface (class 8, SCSI transparent, protocol 0x50) and
    configures its bulk IN and OUT endpoints, including the SuperSpeed burst
    size.
  - **Setup.** At boot, `xhci_storage_start` sends INQUIRY, TEST UNIT READY
    and READ CAPACITY(10), or (16) for large disks, and registers each
    512-byte-sector disk as a block device (`usb0`, …).
  - **Commands.** Reads and writes are READ/WRITE(10) (or (16)), up to
    64 KiB per command, through a bounce buffer of 16 pages that become one
    chained TD. Flush is SYNCHRONIZE CACHE; a stick that refuses it has no
    cache to flush.
  - **Errors.** A stalled endpoint is reset in the controller, its dequeue
    pointer is moved past the failed TD, and the halt is cleared in the
    device. Transport errors get a Bulk-Only reset. NOT READY and UNIT
    ATTENTION are retried after REQUEST SENSE.
  - **Waiting.** Block I/O runs synchronously in the caller's context with
    interrupts off and drains the event ring itself, so the timer's
    `xhci_poll` never competes for events. Other devices' events pass
    through as usual.
- **Boot order:** USB is brought up before the volume scan, and NVMe disks
  are scanned first. The machine's own volumes keep their numbers whatever
  is plugged in; the stick's come after. `native_boot` prefers TweakFS
  volumes, so init starts from the stick's root.
- **The stick image** (`make usb` → `build/tweakos-usb.img`,
  `scripts/mkusb.py`): GPT with the EFI system partition (loader, kernel) and
  a 192 MiB TweakFS root holding `init`, `tsh`, `hello` and a Windows test
  program.
- **Not handled yet:**
  - USB Attached SCSI (UAS-only enclosures);
  - sectors other than 512 bytes;
  - disks plugged in after boot (configured, not mounted);
  - more than two USB disks.

  A stick pulled out while mounted fails its I/O, and TweakFS then goes
  read-only.

### First boot on a real laptop

The first real-hardware boot (an AMD laptop) stopped right after the
loader's "exiting boot services": the kernel never drew anything. These
were the causes, all things QEMU hides:

- **The framebuffer was at 504 GiB.** The kernel used the framebuffer only
  below 4 GiB, and later reached it through the HHDM, which also covers
  4 GiB. The early console now uses it wherever the loader identity-mapped
  it. Right after the kernel's page tables are set up, the framebuffer is
  mapped into its own kernel window (`TWEAK_FBWIN_BASE`, PML4[259]) and
  drawn through that.
- **The kernel's first instruction waited for COM1 forever.** Laptops have
  no serial port, and an absent port can read "never ready". The wait in
  `boot.S` is now bounded (and skipped when the port reads all ones). The
  loader and the kernel's UART driver detect the port once (scratch
  register) and leave it alone if it is absent, instead of spending 100,000
  reads on every character.
- **The loader could allocate above 4 GiB.** Its page tables, handoff and
  memory map are now allocated below 4 GiB (`AllocateMaxAddress`), where
  the kernel can reach them.
- **The loader was stale.** Its objects did not depend on any header, so
  it kept announcing an old version (and would have kept an old handoff
  layout). It now rebuilds when the headers change.
- **Consoles read video memory.** Both the kernel console and `tsh`
  scrolled by copying the framebuffer onto itself, and reads from video
  memory are very slow on real hardware. Both now keep the text themselves
  and scroll by half a screen, redrawing from that copy with writes only.
  On wide screens they draw larger glyphs (the kernel ×2 from 1600 pixels
  and ×3 from 2400; `tsh` ×2 from 2400).

- **SYSRET on AMD.** STAR[63:48] held 0x28 (RPL 0). Intel ORs RPL 3 into
  the SS and CS that SYSRET loads, but AMD loads STAR + 8 and STAR + 16 as
  computed. So on the AMD laptop, user mode ran with SS = 0x30 after every
  system call. The first timer interrupt then saved that selector, and the
  `iretq` back to the process faulted: `#GP(0x30)` in `isr_common`, right
  after the first system calls. STAR now holds 0x2B. QEMU behaves like
  Intel and could not show this.

A QEMU check for the console, serial and allocation fixes: 2560×1600, no serial port at all
(`-serial none`), the TweakOS stick and a foreign NVMe drive. It boots to
the session and the drive is unchanged.

### Booting through Ventoy (0.16.3)

Ventoy boots an image file on its own exFAT/NTFS partition, and the
firmware-level disk it emulates is gone once the kernel runs. To keep the
TweakFS root reachable:

- **Loader** (`probe_ventoy`): reads Ventoy's `VentoyOsParam` UEFI variable
  (normal mode). The loader checks its GUID and checksum and copies the
  image location data (runs of image sectors and where they lie on the
  Ventoy disk) into the handoff (`TweakHandoff.vtoy`, boot protocol v2). In
  memdisk mode it reads `VentoyRamDisk` (address and size of the in-memory
  copy) and reserves that range.
- **Kernel** (`kernel/core/vtoydev.c`): after the USB disks are registered
  and before the volume scan, it finds the Ventoy disk (Ventoy's GUID at
  0x180 of sector 0) and registers `vtoy0`. That device maps each image
  sector through the run list and coalesces contiguous runs into single
  reads and writes. In memdisk mode it maps the copy into its own kernel
  window (`TWEAK_RAMDISK_BASE`, PML4[260]) and registers `vtoyram`.
- **Parsing** (`kernel/core/ventoy.c`): shared by the loader and the kernel,
  with host tests in M8.

Found along the way: a USB stick that answers its first command with UNIT
ATTENTION, which is normal, used to hang the storage setup. The retry
waited for timer ticks with interrupts off. It now spins a bounded time
instead.


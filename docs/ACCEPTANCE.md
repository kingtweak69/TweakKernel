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
| `TweakKernel 0.4.0-m3` | Kernel banner, version, and architecture string |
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

The banner version is `TweakKernel 0.4.0-m3`. `M0_OK` is still required. It is
printed before any user process starts. The frozen M0 tag remains `v0.1.0-m0`.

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
| `M1_OK TweakKernel 0.3.0-m2` | Printed only after ring 3, two syscall entries, a preempt, `#PF`, `#UD`, init's map and handle, the rejected handle, the unknown syscall, and clean exits from `tweak-init` and `m1-worker` |

`fault: leaked`, `ud: leaked`, `init: invalid accepted`, and `reap: leak` must
not appear. `M1_OK` must come after `vec=6`, `init: mapped`, `id=4 -> -5`,
`id=99 -> -1`, both clean exits, and the page fault. M1 does not halt. The
frozen M1 tag remains `v0.2.0-m1`. Later processes may still be running.

Host tests cover non-canonical spans, W^X, the SYSRET resume predicate,
contained vectors versus NMI and double fault, generational handles (stale
id, other table, kernel pointer), scheduler rejection of two `RUNNING` slots
and of unknown states, blocked and zombie slots not being picked, map
rollback when the handle is not installed, ELF rejection of `ET_DYN`,
overlap, write+execute, and a non-executable entry, capability rights, and
the port queue. They do not replace the QEMU markers.

## M2 acceptance

`make qemu` also requires these markers, and `M2_OK` must come after `M1_OK`
and after every marker in this list:

| Marker | What it proves |
|---|---|
| `sleep: woke` | `m2-parent` blocked on `TWEAK_SYS_SLEEP` and resumed |
| `proc: block` | A task left the run queue |
| `proc: wake` | The timer made that sleeper runnable again |
| `anon: unmapped` | Anonymous memory was mapped, written, and unmapped |
| `spawn: rejected` | An unknown executable name did not create a process |
| `child: perm` | The child's send-only port handle rejected receive |
| `ipc: recv` | The parent received `ping` from the isolated child |
| `wait: stale` | A second wait on the closed process handle failed |
| `reap: balanced` | Four spawned children freed exactly the pages they held |
| `orphan: detached` | `m2-parent` exited while `m2-hold` was still alive |
| `orphan: child` | That child ran after the parent was gone |
| `orphan: exited` | The child then exited and its pages were already released |
| `orphan: reused` | The child's slot was allocated again |
| `orphan: reaped` | The process that reused the slot exited and was reaped |
| `M2_OK TweakKernel 0.3.0-m2` | All of the above, plus the parent's clean exit |

M2 is frozen at `v0.3.0-m2`. Out of scope: SMP, filesystems, storage, networking, USB,
audio, GPU, a GUI, and any POSIX or Linux personality.



Host tests also cover the handoff magic, virtual-address split, UEFI descriptor
stride, physical allocator, heap, and the linked kernel ELF program headers
(higher-half entry, load address `0x200000`, text not writable). They do not
replace the QEMU boot.

Out of scope for this bar: SMP, filesystems, networking, USB, audio, GPU
acceleration, ACPI interpretation, and any POSIX personality.


## M3 acceptance

Run `make test` and boot repeatedly with `make qemu`. The runner requires
all M0–M2 markers, preserving the exact historical M1/M2 versioned strings,
then these M3 markers, with no `m3: FAIL`, panic, or page-accounting leak:

| Marker | Evidence |
|---|---|
| `m3: copy and protect` | Bad/null/noncanonical/kernel/cross-page pointers fail; RO copy destination is rejected; RW→RX code executes; close invalidates mappings |
| `m3: vm reuse and exhaustion` | 600 zero-filled map/unmap cycles, two 1 MiB maps exhaust the window, close makes space reusable |
| `m3: handles and queues` | Rights narrowing, stale/duplicate close, table exhaustion, bounded queue full/length checks, three rounds of port-pool reuse with queued messages |
| `m3: lifecycle and faults` | Four blocking deliveries, ten detached-child cycles, zombie close, RO/NX/divide/#NM faulted children reaped |
| `M3_OK TweakKernel 0.4.0-m3` | M3 parent exited 0, no process records remain, all accounted pages balanced |

The marker is emitted by the kernel after cleanup, not by a user program.
The runner checks ordering after M2, each M3 stage and the clean parent exit.
Timeout status 124 is expected for the final halted kernel, not a failure.
Unexpected QEMU statuses fail validation.

Additional host binaries exercise production handle/heap/queue/range code and
production page-table/copy code. The latter replaces only architecture access
and physical allocation with a bounded simulated RAM, so table OOM, overlap,
all-or-nothing protection and copy validation are deterministic. It does not
simulate hardware permission enforcement or TLB invalidation; QEMU tests both
using actual user stores and instruction fetches.

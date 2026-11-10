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
| `TweakKernel 0.5.0-m4` | Kernel banner, version, and architecture string |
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

The banner version is `TweakKernel 0.5.0-m4`. `M0_OK` is still required. It is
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
`id=32767 -> -1` (an unassigned call; 99 until 0.17.0), both clean exits, and the page fault. M1 does not halt. The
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


## M4 acceptance

Run `make test`, `make test-sanitize`, and boot repeatedly with `make qemu`.
The runner requires every M0–M3 marker (historical M1/M2/M3 strings are
unchanged), then the markers below in this order, exactly one `M4_OK`, and no
`m3: FAIL`, `m4: FAIL`, `acceptance: incomplete`, `PANIC:` or page leak.

| Marker | Evidence (ring 3 unless stated) |
|---|---|
| `fpu: per-thread x87+sse` | Kernel enabled per-thread FP ownership (eager switch); the preceding `fpu:` line reports fxsave vs xsave and whether AVX was enabled (fxsave on qemu64, which lacks XSAVE), FSGSBASE and PKE off |
| `m4: threads` | Two threads of one process run independently, both increment shared memory (4000 atomic adds), distinct TIDs disjoint from the PID, join through WAIT_ANY/WAIT_ONE, exit statuses 100/101 |
| `m4: tls` | Each thread reads its own block through `fs:0` and `gs:0x30` across ≥4 timer ticks of mutual preemption; TLS_SET retargets FS live; kernel/non-canonical bases rejected; the creator's bases stay 0 |
| `m4: fp` | A fresh thread sees the deterministic image (XMM0–15 zero, MXCSR 0x1F80, FCW 0x37F); two threads hold distinct XMM0–15, MXCSR rounding modes and an x87 stack value across ≥6 ticks; the parent's own XMM/MXCSR survive |
| `m4: thread exit and join` | THREAD_EXIT(77) ends only that thread; EXIT_INFO is STATE while running, then reason/status/TID; poll and timed waits time out; dead threads stay signaled; QUERY right enforced; closed handles are BADH; a handle-less thread is reclaimed |
| `m4: event and semaphore` | Auto-reset releases one waiter per set and is consumed; manual-reset releases all and stays set; reset; semaphore limit STATE, release wakes a blocked waiter, counting; WAIT_ANY index, timeout, count/pointer/handle validation |
| `m4: dup and rights` | HANDLE_INFO; rights narrowing, zero/high/amplifying rights PERM; WAIT-only duplicate cannot signal; a duplicate keeps the object after the original closes; stale source BADH; MAP not duplicable; table fill → NOMEM with no leak |
| `m4: vm` | Reserve fixed/default, alignment/range/flag/protection validation, overlap with image and legacy windows; reserve costs nothing; commit zero-fill and preservation; query; uncommitted and inaccessible pages fault for kernel copies; partial protect returns old; NONE and RX transitions keep contents; decommit/recommit zero-fills; 1 GiB sparse reservation; per-call cap; region-table exhaustion |
| `m4: exception` | `#PF` on a NONE page delivered to the registered handler with CR2, handler unprotects and the store retries; `#UD` delivered, a kernel-half resume address refused, edited RBX/RIP restored; a fault inside the handler (`m4-exc`) terminates the process with reason FAULT, vector 14 |
| `m4: section` | Two views alias one frame; object-level W^X (no RX while RW exists and vice versa); bad offsets/placement; PROTECT/RELEASE refused on views; duplication into a child (`m4-child`) with narrowed rights, child maps RW and writes, RO handle refuses RW; views keep the section alive; RX view executes code written earlier through an RW view |
| `m4: process exit` | `m4-mt` EXIT(5) from one thread ends four threads (blocked on an event, sleeping 1000 ticks, spinning); last THREAD_EXIT(11) becomes the process status; PROCESS_TERMINATE needs MANAGE, stops a child whose threads are all blocked, reason KILLED, second terminate STATE |
| `m4: malformed and limits` | THREAD_CREATE with null/kernel/non-canonical entry or stack, unaligned stack, flags, kernel GS base; unknown syscalls; wrong handle types; 15 extra threads reach the 16-per-process limit, all exit, a new one can be created |
| `m4: accounting procs=0 threads=0 objects=0 section-pages=0` | Kernel: no process/thread record, event, semaphore, section or port remains; per-process page balance held; free+heap pages equal their pre-M4 value |
| `M4_OK TweakKernel 0.5.0-m4` | Kernel, after `m4-parent` exited 0 and the accounting above |

`m3-fp` changed meaning: M3 required FP to fault with `#NM`; with per-thread
FP ownership it now requires an unmasked x87 divide-by-zero to be contained
as `#MF` (vector 16), still reaped with status -1.

Host evidence: `tests/test_m4.c` links the production process, thread,
scheduler, wait, object, VM, section, paging, copy, handle and syscall code
and drives it through `syscall_dispatch` and `process_resume_frame`. Only the
CPU (CR3, MSRs, FXSAVE register file, HLT/idle), timer, console and physical
memory are simulated in `tests/kstubs.c`. It does not simulate hardware
privilege checks, TLB behaviour or real FP instructions; QEMU covers those.

The QEMU default timeout is 45 s. On the development host M4_OK appears after
about 13–18 s including firmware; status 124 after the final halt is expected.

## M5 acceptance

Run `make test`, `make test-sanitize`, and boot repeatedly with `make qemu`.
The runner requires every M0–M4 marker (historical versioned strings
unchanged, including `M4_OK TweakKernel 0.5.0-m4`), then the markers below in
this order, exactly one `M5_OK`, and no `m5: FAIL`, `acceptance: incomplete`,
`PANIC:` or page leak. The banner is now `TweakKernel 0.6.0-m5`.

| Marker | Evidence (ring 3 unless stated) |
|---|---|
| `m5: handles` | A process raises its handle limit and holds 65 live handles, well past the inline 16, then frees them |
| `m5: wait-all` | WAIT_ALL times out while one of two events is unset, succeeds when both are set, and consumes both auto-reset events |
| `m5: mutex` | Recursive acquire/release, owner-only release, and a thread that exits owning the mutex is acquired ABANDONED by the next waiter |
| `m5: suspend` | A CREATE_SUSPENDED thread does not run until resumed |
| `m5: context` | GET then SET_CONTEXT redirects a suspended thread's RIP to a new function, which then runs |
| `m5: apc` | A process APC dispatcher is set; an APC queued to a thread in an alertable wait is delivered and runs the user routine |
| `m5: namespace` | A named event is created, a duplicate name collides (STATE), and OPEN by name returns a working second handle |
| `m5: image` | An image section's page is written through an RW view, remapped RX and executed, with an RW data page mapped at the same time; the same page RW+RX is refused |
| `m5: file` | A RAM file write/read round-trips, size tracks writes, reads past EOF return 0 |
| `m5: completion` | COMPLETION_POST/GET round-trips a record and IO_SUBMIT posts a completion carrying the byte count and request id |
| `m5: accounting procs=0 threads=0 objects=0 section-pages=0` | Kernel: no process/thread record, event, semaphore, mutex, section, port, file, completion or named object remains; pages balanced |
| `M5_OK TweakKernel 0.6.0-m5` | Kernel, after `m5-main` exited 0 and the accounting above |

Host evidence: `tests/test_m5.c` links the production code and drives it
through `syscall_dispatch`/`process_resume_frame` exactly as the M4 harness
does; it covers the exhaustive edge cases (684 checks). `m5-main` proves the
features in ring 3 on real hardware. XSAVE/AVX is host-simulated and reasoned
for hardware: qemu64 has no XSAVE, so the kernel takes the FXSAVE fallback
(the `fpu:` boot line reports which). The QEMU default timeout is 45 s;
M5_OK appears after about 15–22 s under TCG.

## M7 acceptance

Run `make test`, `make test-sanitize`, and `make qemu`. QEMU now also attaches
`build/data.img` as a read-only NVMe namespace (`-device nvme`). The data disk
is built by `scripts/mkdata.py`: a GPT disk with a FAT32 volume (512-byte
clusters, long names, a deleted entry, a cluster-fragmented file, a UTF-8
name) and a FAT16 volume, holding four Windows images built by clang
(`x86_64-pc-windows-msvc`, `i686-pc-windows-msvc`) and lld-link from
`user/pe/`. The runner requires every M0–M5 marker unchanged, then the
markers below in this order, exactly one `M7_OK`, and no `m7: FAIL`,
`acceptance: incomplete`, `PANIC:` or page leak. The banner is now
`TweakKernel 0.7.0-m7`.

| Marker | Evidence (ring 3 unless stated) |
|---|---|
| `nvme: nvme0 ...` | Kernel: PCI probe found the controller, admin and I/O queues created, namespace 1 identified (512-byte LBAs) |
| `vol: 0 nvme0 part 1 fat32 label=TWEAKGAMES` / `vol: 1 ... fat16 label=TWEAKDATA2` | Kernel: GPT read (both CRCs checked), both FAT volumes mounted |
| `storage: nvme=1 disks=1 volumes=2` | Kernel, before the first user address space exists |
| `m7: volumes` | ABI count 79 and the M7 feature bits; VOLUME_INFO for both volumes, NOENT past the end, size and pointer checks |
| `m7: files` | A file read back byte for byte; `\` vs `/`, case-insensitive names, an 8.3 alias, a UTF-8 long name; NOENT, a directory or a file-as-directory INVAL, bad flags/volume/pointer; write refused with PERM; a FAT16 file |
| `m7: fragmented read` | A 300 KiB file whose clusters are interleaved with another file is read in 64 KiB and odd-sized chunks, forwards and backwards, and matches its generator |
| `m7: directories` | FS_READDIR lists `.`, `..` and four files in order with sizes and attributes, skips a deleted entry and the volume label |
| `image: rejected (32-bit PE ...` / `m7: image rejected` | The i386 `old32.exe` is NOTSUP and a text file INVAL; a plain section is not an image |
| `m7: image map and relocate` | `Hello World.exe` maps at its preferred base 0x140000000, a second copy at another 64 KiB-aligned base; an exported self-pointer equals its own address in both (DIR64 applied); headers R, .text RX; RX→RW→RX allowed, W+X refused; VM_RELEASE refused; IMAGE_UNMAP frees the range |
| `pe: hello from a windows exe` | Printed by `Hello World.exe` itself after checking its DOS header via `__ImageBase`, a relocated pointer, zeroed .bss, writable .data and RSP ≡ 8 (mod 16) at entry |
| `status=119 name=Hello World.ex` / `m7: windows exe ran` | The PE process exits 0x77 through EXIT_INFO; the image object is reused for a second process; argument checks |
| `ldr: imports bound` / `pe: imports resolved by the loader` | `imports.exe` (KERNEL32 imports) is refused without a loader (STATE), then started through `tkldr.dll`, which binds the IAT under VM_PROTECT and calls the entry point |
| `status=120 name=imports.exe` / `m7: imports via loader` | The imported `ExitProcess` exits 0x78 |
| `m7: accounting procs=0 threads=0 objects=0 section-pages=0` | Kernel: no process, thread, file, section or other object remains; every reap balanced; free + heap pages equal their pre-M7 value |
| `M7_OK TweakKernel 0.7.0-m7` | Kernel, after `m7-main` exited 0 and the accounting above |

Without a data volume the kernel logs `m7: skipped, no data volume` after
`M5_OK` and halts; `make qemu` always attaches one.

Host evidence: `tests/test_m7.c` (407 checks) runs the PE, partition and FAT
code on the same artefacts the QEMU run uses and on corrupted copies of them:
25 malformed-header cases, relocation failures, 20 000 random PE header
mutants, broken GPT CRCs, MBR and superfloppy layouts, FAT chain damage,
out-of-volume directory entries, injected device errors and 400 random FAT
metadata mutants. It then drives the production syscall layer with the disk
as a RAM block device, including allocation failure at every step of
IMAGE_CREATE, IMAGE_MAP and PROCESS_CREATE_IMAGE with exact frame
accounting. The NVMe driver itself is exercised only under QEMU.

## M8 acceptance

Run `make test`, `make test-sanitize`, and `make qemu`. After `M7_OK` the
kernel starts `TweakOS/System/init` from the data volume. `scripts/qemu.sh`
now runs QEMU with a monitor socket, and `scripts/qemu-drive.py` types into
the session through QEMU's PS/2 keyboard (`sendkey`), waits for each
command's output on the serial mirror, takes a screenshot
(`build/screen.png`), checks that it shows console text, and quits. The
runner requires every M0–M7 marker unchanged, then the markers below, and no
`panic:`, `init: self-test FAILED` or failed drive step. The banner is now
`TweakKernel 0.8.0-m8`. The default QEMU timeout is now 120 s.

| Marker | Evidence |
|---|---|
| `ps2: keyboard on irq1` | Kernel: i8042 configured (set 1 translation, IRQ1 unmasked) |
| `native: starting init` | Kernel: init loaded as a static PIE from the FAT32 volume |
| `init: TweakOS Native ...` | init (Rust, `tweak-rt`) read its arguments and environment from the startup block and listed the volumes |
| `init: hello| ...argv[1] = world` / `init: pipe ok` | init spawned `hello` with arguments, environment and a pipe as stdout, read its output to EOF and its exit code (2) |
| `init: session started` / `tsh: display ...` / `tsh: ready` | The session shell mapped the framebuffer and opened the keyboard |
| `tsh| ...` lines driven by keystrokes | `vols`; `ls` and `cat` on a quoted path with spaces; `hello one two` (native program, output through a pipe, `[exit 3]`); `cd`/`pwd` with an 8.3 alias; `run "Hello World.exe"` (`[exit 119]`) and `run imports.exe` through `tkldr.dll` (`[exit 120]`); an unknown program reported as not found; `echo` |
| screenshot | At least 2000 pixels in the console text colour and more than half the screen in its background colour |

Host evidence: `tests/test_m8.c` (412 checks, also under the sanitizers)
runs the ELF loader on the three native binaries and the embedded ELF
programs (relocated at two bases: every changed word differs by exactly the
base delta), 15 malformed-header cases, dynamic-section and relocation
damage, and 20 000 random mutants; the PS/2 decoder; and, through the
production syscall layer, spawn (startup block contents, read-only mapping,
handle inheritance with narrowed rights, empty slots, every validation
error, ELF from a RAM file, a 32-bit ELF as NOTSUP, allocation failure at
every step with exact frame accounting), pipes (wrap-around, partial writes,
EOF, broken pipe, rights, pool exhaustion, a blocked reader woken by another
process), keyboard events and modifiers, and display ownership and release.

## M9 acceptance

Run `make test`, `make test-sanitize`, and `make qemu`. The data disk gains a
third GPT partition (TweakFS type `54574B46-5331-4F53-8000-54574B4F5331`)
built by `scripts/tweakfs.py`. It holds `TweakOS/System` (init, tsh, hello,
tkldr.dll, version.txt), `TweakOS/Config` and `Users`, and the kernel now
starts init from it. QEMU boots a writable copy of the disk
(`build/run-data.img`). The runner requires every M0–M8 marker, the banner
`TweakKernel 0.9.0-m9`, and the markers below.

| Evidence | What it shows |
|---|---|
| `rtc: epoch=...` | Kernel: the CMOS clock was read |
| `nvme: ... read-write` / `vol: 2 nvme0 part 3 tweakfs label=TWEAKOS ... rw` | The TweakFS root is mounted writable |
| `native: starting init ... from volume 2 (tweakfs)` | TweakOS Native boots from TweakFS |
| typed session | `vols` shows the root as `tweakfs ... rw (root)`; `mkdir`; `echo > file` and `echo >> file`; `cat` shows both lines; `cp` of a 300 KiB FAT file onto TweakFS (`copied 307323 bytes`) and `sum` of both gives the same CRC; `mv`, `rm`; `ls` and `stat` (26 bytes, a real mtime); removing a non-empty directory is refused; a program's output redirected into a file |
| after QEMU exits | `tweakfs.py check` passes on the partition the kernel wrote (independent implementation); `Users/test/notes.txt` holds exactly the two lines; the copied file is gone; the redirected file holds the program's output and no shell status line |

Host evidence: `tests/test_tfs.c` (424 checks, also under sanitizers) runs
TweakFS against a model with fsck after every operation: indirect and
double-indirect files, holes, truncate and regrow, every error, every
rename form, the busy guard, a 300-entry directory, filling the volume, and
read-only, damaged-superblock, fsck-detection and I/O-error cases. The crash
test cuts the power after each of the 33–153 sector writes of six operation
types; every cut remounts consistent and equal to the before or after
state. Its result image is then checked and read by `tweakfs.py`.
`tests/test_m9.c` (69 checks) drives the syscalls (flag rules, rights,
cross-handle sizes, stat, busy guard, NOSPC, device failure going
read-only) and the RTC date arithmetic.

## M10 acceptance

Run `make test`, `make test-sanitize`, and `make qemu`. QEMU now boots the
data disk twice. The first boot requires every earlier marker with the
banner `TweakKernel 0.10.0-m10`; the second boot reuses the disk the first
one wrote.

| Evidence | What it shows |
|---|---|
| first session: `snap`, `snap create base`, `echo changed > notes.txt`, `mkdir scratch`, `snap list`, `snap rollback base`, `cat notes.txt` | A snapshot is taken, the volume changes, and an immediate rollback restores the original contents (`tfs: volume 2 rolled back to snapshot 1`) |
| `snap create Base` | Names are unique ignoring case (`already exists`) |
| `snap create extra`, `snap delete extra` | Snapshots can be deleted |
| `snap rollback base --boot`, then a new `temp.txt` | A rollback is scheduled; `snap` shows `(rollback at next boot)` |
| after the first boot | `tweakfs.py check` passes on a v2 volume with one snapshot; `scratch` is gone; `snaps` shows `base` scheduled; `temp.txt` exists live but not in `--snap base` |
| second boot: `vol: 2 ... rw snapshots=1`, `vol: 2 scheduled rollback to snapshot 1: done` | The kernel rolled back while mounting, before init |
| second session: `cat temp.txt` (not found), `cat notes.txt`, `snap delete base`, `snap` (`no snapshots`) | The rollback happened; the snapshot can then be removed |
| after the second boot | `tweakfs.py check` passes; no snapshots and no `temp.txt`; `notes.txt` unchanged |

Host evidence: `tests/test_tfs.c` (516 checks, also under sanitizers) adds
snapshots: taking one costs no blocks; changes, renames and removals over
it; rollback reproduces a model of the snapshot exactly, repeatedly, and
the snapshot survives changes made after a rollback; deleting returns the
space once nothing references it; the scheduled rollback happens once, at
a writable mount only; 64-snapshot limit and slot reuse; a 400-step random
run of file operations, snapshots, rollbacks and deletes with fsck after
each step. The power-cut test now runs with a snapshot present and covers
snapshot create, delete, rollback and schedule (ten operation types, every
cut point before or after). Corrupted held maps and snapshot trees are
detected, and `tweakfs.py` checks and lists the C-written v2 image and
reads from its snapshot. `tests/test_m9.c` (102 checks) covers the M10
calls: errors, the record, the open-file guard, scheduling, and deletes.

## M11 acceptance

`make qemu` now boots the data disk four times (banner `TweakKernel
0.11.0-m11`). The first two boots are the M10 runs. At the end of the
second, the session takes snapshot `good`, starts a one-boot trial with
it, and then breaks the system the way a bad update would, by overwriting
the session shell with a text file.

| Boot | Evidence | What it shows |
|---|---|---|
| 2 | `snap trial good` → `trial armed`, `snap` shows `trial fallback: 1 more unconfirmed boot allowed`; afterwards `tweakfs.py snaps` shows `(trial fallback, 1 boots left)` | A trial is recorded on disk |
| 3 | `vol: 2 trial boot, fallback snapshot 3, 0 more boots before it falls back`, `init: spawn tsh --stdio failed`, `init: self-test FAILED` (since M14 init's self-test starts the session shell), and no `boot confirmed` | The broken boot is counted and never confirmed |
| 4 | `vol: 2 unconfirmed trial, rollback to snapshot 3: done`, then `init: session started`, `tsh: ready` | The kernel fell back while mounting and the system works again |
| 4 | `snap trial good 2`, `snap confirm` (`tfs: volume 2 boot confirmed, trial ended`), `snap confirm` again (`no trial to confirm`) | Confirming ends a trial |
| after | `tweakfs.py check` passes; `TweakOS/System/tsh` is an ELF file again; no trial or rollback pending | |

Host evidence: `tests/test_tfs.c` (551 checks) covers trials: argument
errors, read-only mounts not counting, unconfirmed boots falling back on
the right mount and only once, a confirmed trial keeping the changes, any
rollback ending a trial, a scheduled rollback winning over a trial, and the
fallback guarded against deletion. The power-cut test adds arming a trial
(eleven operation types). `tests/test_m9.c` (118 checks) covers the flag
rules, the list flags and `FS_BOOT_CONFIRM`.

## M12 acceptance

The first QEMU boot (banner `TweakKernel 0.12.0-m12`) adds a USB keyboard
and a USB mouse (`usb-kbd`, `usb-mouse`) to the xHCI controller the
firmware boots from. Every command of that session is typed through the
USB keyboard; later boots have no USB input devices and type through PS/2.

| Evidence | What it shows |
|---|---|
| `xhci: 0:2.0 ports=8 slots=16 ...` | The controller was taken from the firmware, reset and started |
| `usb: port 1 super-speed 46f4:0001, not a boot keyboard or mouse` | The boot USB stick is enumerated and left alone |
| `usb: port N ... keyboard ep 81 ...`, `usb: port N ... mouse ep 81 ...`, `usb: devices=3 keyboards=1 mice=1` | Both HID devices were addressed, configured in boot protocol and opened |
| `usb: port N first keyboard report`, and no `ps2: first key` in that boot | The session's keys came over USB |
| `mouse` in tsh, then monitor `mouse_move 30 -12`, left click, `mouse_move 5 5`, right click, then a key: `mouse: moved +35,-7  wheel +0  clicks: left 1 right 1 middle 0` | Mouse motion and buttons reach a program exactly |
| second boot: `usb: devices=1 keyboards=0 mice=0`, `ps2: first key` | Without USB input, PS/2 still works |

Host evidence: `tests/test_m8.c` (441 checks, also under sanitizers) adds
the pointer queue through the syscalls (merging, saturation, overflow,
faults) and the HID layer: QEMU's keyboard descriptor and a keyboard and
mouse combo with a non-HID interface, an OUT endpoint and an alternate
setting; malformed descriptors (wrong type, zero length, overrun, short
interface, truncated); 20,000 mutated descriptors; interval conversion; and
keyboard and mouse reports, including rollover and short reports, read back
as events.

## M13 acceptance

In the first QEMU boot (banner `TweakKernel 0.13.0-m13`) the USB keyboard
sits behind a USB hub (`usb-hub` on root port 2, `usb-kbd` on hub port 1)
and the mouse is on root port 3. During the session the monitor plugs and
unplugs devices.

| Evidence | What it shows |
|---|---|
| `usb: port 6 full-speed 0409:55aa hub with 8 ports`, `usb: port 6.1 full-speed 0627:0001 keyboard ...`, `usb: devices=4 keyboards=1 mice=1 hubs=1` | The hub is set up and the keyboard behind it is found at boot |
| `usb: port 6.1 first keyboard report`, and no `ps2: first key` | The session is typed through the hub |
| `device_add usb-mouse,...,port=2.2` + `device_del mouse0` → `usb: port 6.2 ... mouse`, `usb: port 7 disconnected`, and `mouse` reports exactly `moved -7,+9 ... middle 1` | Hot-plug behind a hub and unplug on a root port; the new mouse works |
| `device_add usb-kbd,...,port=4` → `usb: port 8 ... keyboard`; `device_del kbd0` → `usb: port 6.1 disconnected`; typing continues and `usb: port 8 first keyboard report` | Hot-plug on a root port; the keyboard behind the hub goes away cleanly |
| `device_del hub` → `usb: port 6.2 disconnected`, then `usb: port 6 disconnected` | Unplugging a hub tears down what hangs off it, leaves first |

Host evidence: `tests/test_m8.c` (455 checks, also under sanitizers) adds
QEMU's hub configuration descriptor, hub descriptors (valid, USB 3 type,
0 and 16 ports, short), port speeds from `wPortStatus`, route strings at
every tier including too deep and bad port numbers, and the release of
held keys when a keyboard disappears.

## M14 acceptance

Banner `TweakKernel 0.14.0-m14`. Every boot's init self-test now also runs
the session shell the way a terminal (TweakShell) hosts it.

| Evidence | What it shows |
|---|---|
| `tsh-stdio: ready`, `tsh-stdio\| 2:/> echo terminal mode works`, `tsh-stdio\| terminal mode works`, `init: tsh --stdio ok` | `tsh --stdio` read a scripted stdin pipe, echoed and ran the command, wrote its output with ANSI color sequences to the stdout pipe, and exited 0 on `exit` |
| `init: session program 2:/TweakOS/System/tsh []` | init read its session setting (none on this disk, so `tsh`) |

TweakShell's own run on TweakKernel (its `targets/tweakkernel`) sets
`TweakOS/Config/session` to start TweakShell, which starts `tsh --stdio`.


## M15 acceptance

Banner `TweakKernel 0.15.0-m15`.

| Evidence | What it shows |
|---|---|
| `init: wall clock 20YY-MM-DD HH:MM:SS UTC` on every boot | `CLOCK_WALL` (97) returns the RTC time from boot plus elapsed ticks, and tweak-rt turns it into a UTC date |
| M9 host tests: `CLOCK_WALL` is STATE before a clock is set, the exact boot time after it, plus 2.5 s after 250 ticks; `ABI_INFO` reports 98 calls and `WALL_CLOCK` | the call and its feature bit |
| `m4: process exit` (in-kernel M4 suite) | a process can create 63 threads beside its first one (64 in all), and the 64th extra thread is refused with NOMEM |
| M3 host tests: `sched takes a full-size table`, `sched rejects an oversized table` | the scheduler accepts the larger thread table |

## Real hardware: the laptop boot

A fifth QEMU boot stands in for a PC that is not set up for TweakOS. Its
NVMe drive is a copy of the boot disk (GPT, EFI partition) followed by 64
MiB of random data, and it holds no TweakOS. The boot must:

- skip the M7 suite (`m7: skipped, no test data disk`), because that suite
  needs QEMU's test disk;
- find no init (`native: no TweakOS/System/init on any volume`);
- print the hardware summary (`cpu`, `memory`, `display`, `disk`, `volume`,
  `usb`), and the screenshot must show it on the kernel console;
- leave the drive's SHA-256 unchanged.

See `docs/REAL-HARDWARE.md` for writing the stick and booting it.

## M16 acceptance

Banner `TweakKernel 0.16.0-m16`. `make qemu` boots seven times.

| Boot | Evidence | What it shows |
|---|---|---|
| 1–4 | `usb: port 1 super-speed 46f4:0001 storage, bulk in 81 out 2`, `usb: usb0 QEMU QEMU HARDDISK, 33 MiB`, `vol: 3 usb0 part 1 fat16 label=TWEAKKERNEL`, `storage: nvme=1 virtio=0 usb=1 disks=2 volumes=4`; M7 checks volume 3 | The boot stick is read as a disk through USB mass storage; the NVMe volumes keep numbers 0–2 |
| 5 | as before (laptop boot) | unchanged |
| 6 | stick = `tweakos-usb.img` only, plus the laptop's foreign NVMe drive: `vol: 2 usb0 part 2 tweakfs label=TWEAKOS`, `native: starting init`, `init: tsh --stdio ok`; typed: `vols`, `mkdir`, `echo >`, `cp`, `sum`, `run "/Games/Hello World.exe"` (exit 119), `snap create stick`, `cat` | TweakOS Native runs entirely from the stick, reading and writing it over USB |
| 7 | the same stick again: `cat /Users/me/note.txt` → `written to the stick`, `snap` lists `stick` | Writes persist on the stick |
| after | `tweakfs.py check` of the stick passes; the stick holds `Users/me/note.txt`; the foreign drive's SHA-256 is unchanged | TweakFS stays consistent over USB, and the PC's drive is never written |

**0.16.8: every xHCI controller.** Laptops spread their ports over two or
three xHCI controllers; earlier kernels drove only the first, so a mouse on
another one never powered up (no light on an optical mouse). Boots 6 and 7
now put the keyboard and a mouse on a second controller (`qemu-xhci`
`xhci2`), the stick staying on the first: `xhci: 2 controllers, 2 running`,
`usb: devices=3 keyboards=1 mice=1 hubs=0`, and the whole session is typed
through the keyboard on the second controller.

**0.16.9: no lost keys during disk I/O.** A USB disk operation waits with
interrupts off and used to drain only its own controller's events, so a
keyboard on another controller went unread for the whole wait: its queue
(16 events) overflowed and keys were lost ("echo written to the stick" arrived
as "echo writtent"; CI's slower runners hit it in boot 6). Synchronous waits
now also drain the other controllers, and poll the PS/2 keyboard. The same
starvation hit NVMe: a file-system write is one syscall, which runs with
interrupts off, so the tick could not poll while it waited on the drive (CI's
boot 1 once got "cat /Users/testxt"). NVMe completion waits now poll the
keyboards and mice too (`input_poll_in_wait`, the tick's own poll, never
nested). Boot 6 throttles the stick to 4
operations a second (`throttling.iops-total=4`), so every wait is long and the
typing overlaps it; 0.16.8 fails that boot, 0.16.9 passes.

**0.17.1: mouse wheels.** Boot-protocol reports often leave the wheel
out, so a mouse whose HID report descriptor makes sense is now read in
report protocol (`hid_parse_mouse_layout`): buttons, X and Y (8 or 16
bits), the wheel, report IDs. Anything else stays in boot protocol. Boot 1
turns QEMU's mouse wheel and checks that the shell's `mouse` command sees
it. The M8 host tests parse QEMU's mouse descriptor and a gaming mouse's
(report ID 1, 16-bit motion, a second consumer-control report). They also
check keyboard, truncated and empty descriptors and 20,000 mutated
descriptors, and that the configuration's HID descriptor gives the report
length.

**0.17.1: Num Lock.** Num Lock (usage 0x53) toggles `TWEAK_MOD_NUM` in the
key events' mods, as Caps Lock toggles `TWEAK_MOD_CAPS`. It starts off,
and both locks toggle even when nothing has the keyboard open. The PS/2
driver sets the keyboard's lights to match (`SET LEDS`, with the bits
sent when the keyboard ACKs) at start and on every change. Before this,
Num Lock did nothing and a firmware-lit light never went out. The M8
host tests check the toggle; TweakDesktop's USB boot test types digits
after pressing Num Lock in QEMU.

**0.17.0: GPU survey and kernel log.** Boot 1 checks the survey's lines for
QEMU's standard VGA (`gpu: 0:1.0 QEMU 1234:1111 class 0300`) and that the
firmware's framebuffer is found in its BAR 0. Its shell script runs
`log gpu`, which reads the same lines back through `KLOG_READ`. QEMU has
no AMD or NVIDIA GPU, so the AMD discovery parser (`kernel/core/amdip.c`)
is tested on the host (`make test-gpu`, also under ASan/UBSan): tables
laid out like a Radeon 780M's in binary header versions 1 and 2, discovery
tables v1, v3 and v4 (with 64-bit bases), one to three dies, corrupt
signatures, checksums and sizes, and 20,000 mutated tables.

**0.19.0: networking.** Boot 1 has an Intel e1000 on QEMU's user network.
`scripts/qemu-netserve.py` runs on the host side (10.0.2.2): HTTP on port
18080, HTTPS on 18443 with a certificate from a test CA it makes at start
(for `tweakos.test` and 10.0.2.2), and a DNS responder on port 53 that
knows only `tweakos.test`. The shell script runs `net` (link, DHCP), then
`net get` for:
- a redirect;
- a chunked reply;
- a 2 MiB file saved with `-o`, whose CRC-32 `sum` checks;
- HTTPS without the test CA, which must fail with `UnknownIssuer`;
- the CA itself, then HTTPS with `--ca`, which must pass.

With the DNS responder, it also runs:
- `net dns` for a known and an unknown name;
- HTTPS by name, through `--dns 10.0.2.2`.

Binding port 53 needs root or `net.ipv4.ip_unprivileged_port_start` <= 53
(CI sets it); without it the DNS steps are skipped. QEMU's CPU gets
`+rdrand`, which TLS needs.

**0.20.0: PC BIOS and VirtIO.** Boot 10 is a KVM VPS of the kind Contabo
rents: QEMU's i440fx machine with SeaBIOS (no UEFI), the stick image as a
virtio-scsi disk, and a virtio-net card. It checks:
- the BIOS loader's lines (`tweakboot: TweakKernel BIOS loader`,
  `firmware: PC BIOS`);
- the VirtIO disk (`virtio: vscsi0`, `storage: nvme=0 virtio=1 ...`) and
  its TweakFS volume;
- a file the session writes, which must be in the image afterwards;
- `net` over virtio-net: DHCP, an HTTP download, and a saved static
  address that the next `net get` uses.

The modern and legacy VirtIO transports and virtio-blk were also booted
by hand. The host tests cover `PCI_CONFIG_READ` (owner only,
dword-aligned, below 256).

The M8 host tests add the storage descriptor parser (QEMU's USB 3 stick
with SuperSpeed companions; hub, non-SCSI, UAS, interrupt-endpoint and
malformed descriptors), CBW/CSW encoding and checking, READ/WRITE(10/16),
READ CAPACITY(10/16) and sense keys.


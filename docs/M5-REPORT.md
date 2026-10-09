# TweakKernel M5 engineering report

Milestone 5 turns the M4 process/thread/object substrate into a fuller
NT-friendly runtime. Branch `develop/m5`, base `v0.5.0-m4`
(`378bc5480f87e000111afc7da61fdec81a8d9110`). ABI version stays 2; syscalls
0–47 keep their numbers and contracts; M5 appends 48–70. Nothing is tagged
or pushed.

The sections below separate, per the brief: **implemented**, **host-tested**,
**QEMU-verified**, **mutation-tested**, **reasoned only**, **unverified**,
and **deferred**.

## 1. Commits (eight reviewable chunks)

```
96422af growable per-process handle tables (opt-in, M4 id layout preserved)
4ddb5ed WAIT_ALL and mutex objects in the generic dispatcher
f0df7e0 thread suspend/resume, terminate, get/set context, user APCs
bee617a named object namespace (global, flat, weak names)
0f58367 XSAVE/AVX architectural extended state (with FXSAVE fallback)
fd8e5f5 image sections, RAM file objects, I/O completion queues, async submit
6b440f9 SMP groundwork - real atomics/spinlock, atomic refcount, locking design
cac5352 ring-3 acceptance workload, QEMU markers, version 0.6.0-m5
```

## 2. Implemented

**Growable handle tables.** 16 inline slots and a default limit of 16 (the
exact M4 table and exhaustion point). `HANDLE_LIMIT` (48) raises a process's
own ceiling to 4096; the table then doubles on the heap on demand. Slots
1–255 keep the exact `(generation << 8) | slot` id; higher slots carry the
high slot bits in id bits 32–39. Growth failure leaves the table unchanged;
teardown frees the grown array. No ABI layout changed and no old id moved.

**WAIT_ALL and mutexes.** `kobj_signal` now offers an object to every queued
waiter in FIFO order; the thread layer decides completion, so a wait-all
completes only when all its objects are signaled for that thread and then
consumes them atomically (nothing consumed on poll/timeout/cancel/death;
duplicate objects are INVAL). Mutexes (50/51) are NT mutants: thread
ownership, bounded recursion (STATE at the ceiling), owner-only release, and
abandonment on thread/process death reported once as `WAIT_ABANDONED`.
`WAIT_MULTIPLE` (49) carries the ALL and ALERTABLE flags.

**Thread control.** Suspend/resume (52/53) with a suspend count (a suspended
thread never runs and never consumes a wait; resume re-offers it); terminate
(54); CREATE_SUSPENDED. GET/SET_CONTEXT (55/56) over a 1024-byte versioned
`TweakThreadContext` (control/integer/segment/FP/AVX groups); a non-self
target must be suspended. User APCs (57/58/59) with alertable waits: a
per-thread bounded queue, a process dispatcher the kernel enters on the user
stack (it never runs the callback itself), delivery preferred over signaled
objects in an alertable wait, and process termination on an unwritable stack.

**Named namespace.** Global, flat, case-sensitive; names 1–63 bytes of
printable ASCII; weak (removed from an object's destroy). `NS_CREATE` (60,
create-or-open) and `NS_OPEN` (61) for events, semaphores, mutexes, sections.

**Image sections, files, I/O completion.** `SECTION_CREATE` flag IMAGE makes
W^X per page (disjoint RW/RX in one section for PE mapping) while no page is
ever both. File objects (62–65) over a bounded RAM backend with explicit
offsets. I/O completion queues (66–68), waitable and level-triggered like a
port, with a blocking GET that delivers the record to the waiter. `IO_SUBMIT`
(69) presents the transfer as an async request that posts a completion;
`IO_CANCEL` (70) is the groundwork entry point.

**XSAVE/AVX.** CPUID/XSAVE/AVX detection, OSXSAVE+XCR0 configured explicitly
(confined to x87|SSE|AVX, AVX only when the CPU has it), area sized from leaf
0xD, XSAVE/XRSTOR when present, FXSAVE fallback otherwise. The per-thread FP
area grew to 1024 bytes, 64-byte aligned. Context import validates before
restoring (reserved MXCSR rejected; AVX refused when off).

**SMP groundwork.** Real atomics/spinlock primitives; the cross-process
`KObject` refcount is now lock-free atomic with exactly-once destroy;
per-CPU state scaffolded; `tweak_cpu_count()` returns 1. ARCHITECTURE.md
carries the full locking architecture (per-structure ownership, the
`LOCK_SCHED > LOCK_AS > LOCK_HANDLES > LOCK_OBJPOOL > LOCK_NAMESPACE >
LOCK_DISPATCH` ordering, and the M6 AP/TLB-shootdown plan). No placebo locks.

New fixed pools: 32 mutexes, 16 files (≤ 1 MiB), 16 completion queues (32
records each), 64 namespace entries.

## 3. Host-tested

`tests/test_m5.c` links the production process, thread, scheduler, wait,
object, handle, VM, section, I/O, namespace and syscall code and drives it
through `syscall_dispatch`/`process_resume_frame`, with hardware simulated in
`tests/kstubs.c` (including a simulated AVX CPU for the context tests). It
adds **684 checks**; the full host suite is **684 (M5) + 472 (M4) + 125 (M3)
+ 147 (M0–M2) = 1428**, all passing, and all passing again under ASan +
UBSan + LeakSanitizer with no reports. Coverage includes WAIT_ALL atomicity
(event/event, event/semaphore, semaphore/semaphore, duplicates, timeout
before the final signal, process death while blocked, handle closure holding
references, signal races), mutex ownership/abandonment/recursion, APC
queue/delivery/alertable waits/queue-limit/bad-stack/cross-process,
suspend/resume (including a suspended waiter and a suspended mutex waiter),
get/set context (RFLAGS/RIP/RSP/segment/MXCSR sanitization, suspend
requirement, self vs other), growable handles and stale ids after growth,
namespace collisions/type-errors/weak-lifetime/table-full, image per-page
W^X, file read/write/clamp/capacity/rights, completion post/get/blocking/
rights, async submit + validation, and the SMP primitives + bounded atomic
refcount.

## 4. QEMU-verified

`user/m5main.c` runs in ring 3 on real hardware (QEMU q35, qemu64) after
M4_OK and exercises every feature, printing ten ordered markers
(`m5: handles`, `wait-all`, `mutex`, `suspend`, `context`, `apc`,
`namespace`, `image`, `file`, `completion`) and then exiting 0, after which
the kernel checks that no object of any kind remains and prints
`M5_OK TweakKernel 0.6.0-m5`. The image test writes a function through an RW
view, remaps the page RX and **calls it**, with an RW data page mapped at the
same time — the per-page W^X path exercised for real. **Three consecutive
boots pass** (`M5 acceptance passed (QEMU status 124)`), each with exactly
one `M5_OK` and the markers in order. The `fpu:` boot line reads
`fxsave area=512 xcr0=0 avx=off`: qemu64 has no XSAVE, so the kernel takes
the FXSAVE fallback.

## 5. Mutation-tested

26 targeted mutations of the highest-risk mechanisms, each rebuilt, run and
reverted; **all 26 were killed** by the host suite:

- WAIT_ALL / mutex (4): wait-all completing on a single object, the signal
  loop stopping at a non-completing head, abandonment not recorded, the
  duplicate-object check removed.
- Thread control (9): RFLAGS not sanitized, kernel RIP accepted, reserved
  MXCSR accepted, a suspended thread still consuming, SET on a running
  target, suspended threads left runnable, an APC delivered despite a failed
  stack write, APC not preferred over signaled objects, MANAGE-implied rights
  widening a narrowed handle.
- Namespace (5): destroy not forgetting the name, charset not validated,
  collision not detected, open amplifying rights, lookup ignoring type.
- XSAVE/AVX (3): import accepting reserved MXCSR, the AVX-off guard removed,
  export omitting the AVX bit.
- Image / I/O (5): image per-page W^X check removed, file read not clamped,
  file write ignoring capacity, completion post not signalling, submit
  dropping the write-right check.

## 6. Reasoned only

- The XSAVE/XRSTOR save/restore path and the AVX context group: the logic is
  exercised with a simulated AVX CPU in the host suite and reasoned against
  the SDM/APM, but qemu64 exposes no XSAVE so neither runs on the boot CPU.
- The giant-lock / fine-grained locking design in ARCHITECTURE.md: the
  primitives are real and the atomic refcount is wired, but the per-structure
  locks are designed, not yet acquired (there is one CPU to contend).

## 7. Unverified

- Real AMD/Intel silicon, and any CPU that actually enables XSAVE/AVX (the
  explicit OSXSAVE/XCR0 setup and the XSAVE area sizing run only there).
- KVM (only TCG was available); the behaviour is hypervisor-independent.
- Multi-CPU anything (no AP is started).
- Host sanitizers do not cover privileged instructions on the CPU.

## 8. Deferred (to M6 or TweakWin)

- SMP: AP bring-up, per-CPU GS/TSS/IST, IPIs for cross-CPU thread stop and
  TLB shootdown, fault-recoverable user copies, and acquiring the designed
  locks. Explicitly M6.
- Copy-on-write section views and file-backed (disk) sections; the current
  backends are anonymous/RAM.
- A real storage/filesystem driver; the file backend is in-memory only, so
  `IO_SUBMIT` completes synchronously and `IO_CANCEL` has nothing to cancel.
- DIRECTORY objects / hierarchical namespace walk (the type tag is reserved;
  the namespace is flat).
- Vectored/SEH unwinding and FP state inside the exception record (TweakWin).

## 9. Known limitations

- UP, non-preemptible kernel; the SMP lock points are documented, the
  primitives exist, and only the refcount is lock-free so far.
- Fixed pools (8 processes, 32 threads, 16 threads/process, 32 events, 16
  semaphores, 32 mutexes, 16 sections, 16 files, 16 completion queues, 64
  namespace entries, 8 ports, 64 VM regions/process); the handle table is the
  only one that grows (to 4096).
- Spawn still launches only embedded images.

## 10. What TweakWin can now do more easily

WaitForMultipleObjects(TRUE) → WAIT_MULTIPLE|ALL; CreateMutex/ReleaseMutex
with WAIT_ABANDONED → mutex objects; QueueUserAPC and alertable waits → the
APC path; SuspendThread/ResumeThread and GetThreadContext/SetThreadContext
and CREATE_SUSPENDED → thread control; a large handle table past 16 without
an ABI break; \BaseNamedObjects → the namespace; mapping a PE with .text RX,
.rdata R and .data RW from one section without copying → image sections;
file handles and I/O completion ports → the file and completion objects;
AVX context in GetThreadContext where the CPU supports it.

## 11. Git status

Branch `develop/m5`, eight commits on top of `v0.5.0-m4`, tree clean.
Nothing tagged, nothing pushed. `main` untouched.

## Reproducible validation

```sh
make clean && make -j8
make test            # 1428 checks
make test-sanitize   # the same under ASan/UBSan/LSan
make qemu            # repeat; expect "M5 acceptance passed (QEMU status 124)"
```

# TweakKernel M4 engineering report

M4 scope: separate processes from threads and give both native programs and
the future TweakWin personality a coherent object, wait and memory substrate.
Implementation commit: `03eca90` on `develop/m4`. Version string `0.5.0-m4`.
**Not tagged and not pushed.** Nothing here provides Windows application
compatibility by itself; it provides kernel primitives TweakWin can map onto.

## 1. Baseline and discrepancies found before work

* Start: `develop/m3` = `main` = `60596d2cb87b7abff3c830809b2a29a1c658f116`
  (annotated `v0.4.0-m3`), clean tree. M4 branch `develop/m4` created from it.
  No history or tag was rewritten.
* The repository lives at `/home/user/TweakKernel` (the brief said
  `~/tweakkernel`, which does not exist). Tags were not present locally; they
  were fetched from `origin` and match the brief (`v0.3.0-m2` = `b233788`).
* QEMU and OVMF were not installed; Ubuntu `qemu-system-x86` 8.2.2 and `ovmf`
  were installed into the container. Baseline then passed: 272/272 host
  checks and the M3 QEMU acceptance.
* M3 assumptions that break with threads, fixed rather than layered over:
  a blocked RECV relied on "one thread per address space" for the port's
  lifetime; interrupt entry never executed SWAPGS (user GS forced to 0);
  `m3-fp` asserted FP faults with `#NM`.
* Pinned by M2/M3 programs and therefore preserved: `TWEAK_SYS_ABI` returns 2;
  16 handle slots per process.
* `docs/ARCHITECTURE.md` said M2 "is not tagged"; corrected.

## 2. Implemented

**Process/thread model.** `Process` owns address space, VM regions, handle
table, identity, parent link, page charge, exit state and the exception
entry; `Thread` owns TID, scheduling state, saved frame, kernel stack,
FXSAVE image, FS/GS bases, wait blocks, exit state and in-exception flag.
Threads share the process address space and handle table. 8 processes,
32 threads, 16 threads per process. PIDs `1..0x3FFFFFFF`, TIDs
`0x40000000..0x7FFFFFFF`: disjoint, never reissued, DWORD-sized.

**Lifecycle.** THREAD_EXIT ends one thread (the last one ends the process);
EXIT and PROCESS_TERMINATE end all threads; an unhandled user fault ends the
process. Teardown order (threads stopped and waits cancelled → section views
unmapped → address space destroyed and balanced → children detached and
handles closed → process signaled) is documented in `ARCHITECTURE.md` and
`process.c`. Records persist while referenced, replacing M2 zombie
bookkeeping with identical observable M2/M3 behaviour.

**Objects.** `KObject` header with bounded refcount, FIFO wait queue and ops
(destroy/signaled/consume). Types: process, thread, port, event, semaphore,
section. Handles carry object pointers; new rights SIGNAL, EXEC, QUERY.

**Waits.** NT-dispatcher-style satisfaction at signal time; waits own object
references; WAIT_ONE and WAIT_ANY (≤8) with tick timeouts and polling;
legacy SLEEP/RECV/WAIT rebuilt on the same machinery.

**Events and semaphores.** Manual- and auto-reset events; counting
semaphores with a maximum. Mutexes deferred (ownership/abandonment semantics).

**FP/SIMD.** Eager FXSAVE/FXRSTOR switch, deterministic initial image, scrub
on exit, AMD FIP/FDP leak mitigation, CPUID baseline check, explicit
CR0/CR4 policy (XSAVE/AVX, FSGSBASE, PKE off).

**TLS.** Per-thread FS and GS bases, set at creation or via TLS_SET,
canonical-user validated, read back on switch. SWAPGS on all ring-3 entries.

**Handle duplication.** Generic, any object type, rights narrowing only,
into self or into a process named by a MANAGE handle; no partial install.

**VM.** Reserve (exact or first fit), commit (rollback on failure), decommit,
release (sparse-skip walk), page-granular all-or-nothing protect, query;
no-access committed pages; W^X everywhere.

**Sections.** Kernel-owned refcounted memory objects, partial views,
per-view protection gated by handle rights, object-level W^X across all
views and processes, safe map unwind, views outlive handles.

**Exceptions.** Process-wide handler entry; per-thread versioned record on
the user stack; validated resume or terminate; nested faults terminate.

**ABI.** Syscalls 19–47 appended (`SYSCALLS.md`); args 3–5 in r10/r8/r9;
fixed-width versioned structs; new error STATE (-8); ABI_INFO feature probe.

**Harness.** Acceptance logic extracted into `kernel/core/accept.c` with the
frozen marker strings; four new ring-3 programs (`m4-parent`, `m4-child`,
`m4-mt`, `m4-exc`).

## 3. Tested (host)

`make test`: **631 passed, 0 failed** = original 147 (`test_main.c`) +
70 (`test_m3.c`) + 55 (`test_paging.c`), sources unchanged, + **359** new
checks in `tests/test_m4.c`. The M4 harness links the production process,
scheduler, wait, object, VM, section, paging, copy, handle and syscall code
and drives it through `syscall_dispatch` and `process_resume_frame`; only
CPU registers/MSRs, the FXSAVE register file, HLT/idle, timer, console and
physical memory are simulated (`tests/kstubs.c`). Coverage:

thread create/destroy and malformed creation; sharing of address space and
handles; TID monotonicity and stale handles; join; exit info; per-process and
global thread exhaustion; process exit with blocked/sleeping/runnable threads
and observers in another process; frame-exact page balance; TLS isolation
and read-back; FP isolation, initial image and scrub; FIFO event wake,
auto/manual reset, semaphore limits, WAIT_ANY validation, port waits;
waiter-owned references when a sibling closes the handle (RECV and legacy
WAIT); delivery into an unmapped buffer; handle duplication, narrowing,
cross-process authority, full-table NOMEM without leak, dead targets; VM
validation, zero fill, preserved commits, no-access pages, partial and
all-or-nothing protect, commit rollback under OOM, reserve+commit unwind,
32 GiB sparse release; section OOM unwind, aliasing frames across processes,
W^X, map unwind under table OOM, teardown that does not free section frames;
exception record layout, malformed resumes, full register restore and forced
IRETQ, unwritable stack, nested fault, TERMINATE action; PROCESS_TERMINATE
authority and blocked victims; process creation failing at every allocation;
kernel-heap exhaustion; ABI constants and struct sizes.

**Mutation check of the harness:** ten deliberate kernel bugs (no wait
cancel on kill, no commit rollback, dup ref leak, no view teardown,
auto-reset not consumed, thread without process ref, no FP save, no FP
scrub, rights amplification, section W^X alias) were each detected; sources
were restored and re-verified.

**Sanitizers:** `make test-sanitize` builds all four host binaries with
`-g -O1 -fsanitize=address,undefined -fno-omit-frame-pointer
-fno-sanitize-recover=undefined`: **631 passed, 0 failed**, no ASan, UBSan
or LeakSanitizer reports. One LSan finding during development was in the
harness itself (host buffers not freed) and was fixed in the harness.

## 4. Verified in QEMU

q35, `qemu64`, one CPU, 512 MiB, OVMF, QEMU 8.2.2 TCG. **Five consecutive
boots of `03eca90`** (banner `build: 03eca90`): each runner exited 0 with
`M4 acceptance passed (QEMU status 124)`, exactly one
`M4_OK TweakKernel 0.5.0-m4`, all M0–M3 markers with historical strings, and
no FAIL/PANIC/leak/incomplete text. All five report identical accounting:

```text
m4: start free-pages=129039 heap-pages=29
m4: accounting procs=0 threads=0 objects=0 section-pages=0 free-pages=128999 heap-pages=69
M4_OK TweakKernel 0.5.0-m4
```

free + heap pages are 129068 before and after M4: the 40 pages are kernel
heap growth for thread stacks, not a leak. Logs differ only in M1-phase
interleaving. Serial logs are kept in ignored `build/evidence/`.

**QEMU mutation check:** with FP save/restore removed, `m4: fp` fails
(`m4: FAIL line 192`); with TLS switching removed, the `fs:0` read faults and
the run ends `acceptance: incomplete`. Both detected.

Ring-3 behaviour demonstrated: independent threads in one process; shared
memory; independent FS/GS TLS; no FP/SIMD leakage under preemption; one
thread exits without killing the process; process exit kills blocked,
sleeping and spinning threads; join via waits; event/semaphore wakeups;
duplication and narrowing, including into another process; reserve/commit
VM; cross-process section sharing; exception delivery and resume; all M0–M3
behaviour.

## 5. Unverified

Physical hardware; AMD CPUs (the FIP/FDP mitigation is untested on real AMD
silicon); CPUs whose firmware enables OSXSAVE/AVX (the explicit CR4 clear is
the defence, exercised only under qemu64 which lacks AVX); `#XM` delivery
(TCG does not raise it; `#MF` is tested); every contained vector through the
exception path (`#PF`, `#UD`, `#GP`, `#BP` host/QEMU-tested); 64-bit tick
wrap; real physical-memory exhaustion in a booted kernel (host-simulated);
multicore anything. Host sanitizers do not cover privileged code on the CPU.

## 6. Deferred

Wait-all, mutexes, alertable waits/APCs; thread suspend/resume and
THREAD_TERMINATE; cross-thread TLS set; per-process handle quotas larger than
16 and dynamic handle tables; named objects (design recorded in
`ARCHITECTURE.md`); async I/O completion ports; job objects; section views
with mixed protections, image sections and PE mapping; protect on views;
AVX/XSAVE state; FP state in exception records; vectored handler chains and
SEH unwinding (TweakWin); kernel-side address-space quota; reclaiming
intermediate page tables before exit; SMP.

## 7. Known limitations

* UP and non-preemptible kernel; SMP lock/shootdown requirements are listed
  in `ARCHITECTURE.md` and none are faked.
* Fixed pools: 8 processes, 32 threads, 16 handles per process, 8 ports,
  32 events, 16 semaphores, 16 sections ≤ 4 MiB, 64 VM regions per process.
* Spawn still only launches embedded images; acceptance workloads remain in
  the kernel boot path.
* Thread stacks are entirely the runtime's responsibility (no guard-page
  policy in the kernel).
* RECV has no timeout: a receiver on a port whose other handles are all
  closed blocks until its process is terminated (mailbox, not a stream
  endpoint; unchanged from M3). WAIT_ONE on the port with a timeout, then
  RECV, is the bounded alternative.
* Legacy WAIT still returns a signed status that can collide with errors;
  EXIT_INFO is the unambiguous replacement.
* M4_OK appears after ~13–18 s under TCG; the runner default timeout is now
  45 s.

**BLOCKER: none for the bounded M4 scope.**

## 8. TweakWin-enabling improvements

GS base per thread for TEBs placed anywhere (`gs:[0x30]` works in ring 3);
DWORD-sized disjoint PIDs/TIDs; process/thread handles that are waitable and
expose exit codes (WaitForSingleObject, GetExitCodeThread/Process);
WaitForMultipleObjects-style WAIT_ANY with NT timeout result 0x102; events
and semaphores with NT semantics; DuplicateHandle with access narrowing and
target-process authority; TerminateProcess; NtAllocateVirtualMemory-style
reserve/commit/decommit/release, exact-address reservation, PAGE_NOACCESS,
VirtualProtect returning the old protection, VirtualQuery; section objects
for shared memory and future image mapping; a KiUserExceptionDispatcher-like
entry with a full context record for SEH.

## 9. Recommended M5

1. Wait-all and mutex objects (ownership, recursion, abandonment), then
   alertable waits and user APC delivery (needed for async I/O and
   `QueueUserAPC`).
2. Dynamic handle tables with per-process quotas, and named objects in a
   bounded directory object.
3. Image sections: per-subsection protections, relocation-free mapping of
   PE images, with loader policy staying in TweakWin.
4. Thread suspend/resume and get/set context (debugging, SEH unwinding,
   `CREATE_SUSPENDED`), FP state in exception records.
5. I/O completion objects on top of the wait machinery, and a first
   filesystem/storage path so TweakWin can load real binaries.
6. XSAVE with AVX state once the state-size policy is designed.
7. Then the SMP groundwork listed in `ARCHITECTURE.md`.

## Reproducible validation

```sh
make clean && make -j4
make test             # 631 checks
make test-sanitize    # 631 checks under ASan/UBSan/LSan
make qemu             # repeat; expect "M4 acceptance passed (QEMU status 124)"
```

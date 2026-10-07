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

## 1a. Security finding from the release review (inherited, now fixed)

**Ring-3 compatibility-mode SYSCALL reached the kernel through an
unprogrammed CSTAR. Inherited from pre-M4 (M1) GDT/MSR setup; fixed on this
branch.**

The GDT built by `arch_gdt_init` (unchanged since M1) placed a *present,
DPL3, 32-bit* code descriptor at index 5, selector `0x2B` (access `0xFA`,
flags `0xC0`: P=1, DPL=3, type=code, L=0, D/B=1). It exists because
`STAR[63:48]` is `0x28`, which fixes the SYSRET selector arithmetic so that
SS is index 6 (`0x30`) and 64-bit CS is index 7 (`0x38`); index 5 is the
SYSRET *compatibility-mode* CS base. SYSRET forges its own CS/SS hidden
state and never reads that descriptor, so its contents were never actually
needed — only the slot position was.

Because the descriptor was present and DPL3, a ring-3 process could far-return
(or far-jump) into `0x2B` and enter **compatibility mode at CPL 3**. On AMD64,
`SYSCALL` executed in compatibility mode dispatches through `IA32_CSTAR`
(`0xC0000083`), not the 64-bit `LSTAR` entry stub. `arch_syscall_init` never
programmed CSTAR, so it held its reset/firmware value (0 here).

Why M4 surfaced it: the M4 entry-path review had to prove that *every* path
from ring 3 into the kernel performs SWAPGS and establishes a trusted kernel
stack. The LSTAR stub does; the CSTAR path does neither, which is what drew
attention to the descriptor that makes CSTAR reachable.

Observed on AuthenticAMD under QEMU 8.2.2 TCG (architectural AMD behavior;
QEMU models the CSTAR dispatch): the compat-mode `SYSCALL` set CPL 0,
CS=`0x08`, SS=`0x10`, loaded RIP from CSTAR=0, left RSP pointing at the
**user** stack, and did **not** swap GS. Control reached RIP 0 in ring 0; the
instruction fetch faulted as a supervisor access (`err=10`) with CS=`0x08`,
which `user_fault_contained` rejects (ring 0), so the kernel took
`panic("unhandled cpu exception")`. Net effect in this configuration: an
unprivileged process could force a kernel panic (denial of service), through
a path that bypassed the syscall entry stub. It did not yield ring-3-controlled
ring-0 execution here only because CSTAR happened to be 0 and page 0 is
unmapped in a user address space — i.e. the safety was accidental, exactly the
"relying on reset state" condition the review was asked to rule out.

On **Intel**, `SYSCALL` in compatibility mode is `#UD`, which would be taken
at CPL 3 and contained as an ordinary user fault; the escalation-to-panic
behavior is AMD-specific. KVM was not available in this environment and is
unverified; the fix does not depend on the hypervisor.

**Fix (smallest hardening, removes reachability):**
1. `kernel/arch/x86_64/gdt.c`: index 5 is left NULL. A far transfer to `0x2B`
   now faults (`#GP`, vector 13) at CPL 3 and is contained like any other user
   fault; the process is terminated with reason FAULT. SYSRET/SYSCALL selector
   arithmetic is unchanged (indices 6 and 7 are written explicitly and do not
   move). This is the only DPL3 descriptor that dropped to compat mode; index 7
   is 64-bit (L=1) and indices 1–3 are DPL0, so compatibility mode is no longer
   reachable from ring 3 at all.
2. `kernel/arch/x86_64/cpu.c` + `syscall.S`: CSTAR is programmed to a
   `syscall_compat_reject` stub as defense in depth, so it can never hold a
   reset/garbage value even if a future change re-exposed compat mode. The stub
   runs only in that hypothetical: it `swapgs`es to the kernel GS, abandons the
   user RSP for the current kernel stack top (`g_arch_gs.kernel_rsp`), and jumps
   into `kernel_compat_reject` which panics deterministically. It trusts no
   user-controlled state and has no path back to ring 3.

**32-bit compatibility mode is not supported in M4; it is deliberately
rejected, not deferred.** No partial 32-bit userspace support was added.

Regression and mutation evidence are in sections 3–4 and 4a.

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

`make test`: **744 passed, 0 failed** = original 147 (`test_main.c`) +
70 (`test_m3.c`) + 55 (`test_paging.c`), sources unchanged, + **472** new
checks in `tests/test_m4.c` (359 from the initial implementation plus 113
added during the adversarial release review). The M4 harness links the production process,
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
were restored and re-verified. A later review round added six more host
mutations (forced-IRETQ ignored, RFLAGS mask allowing IOPL/NT, view teardown
keeping the exec-view count, semaphore not consumed, kill keeping the
in-exception flag, object waits never timing out), each detected.

**Sanitizers:** `make test-sanitize` builds all four host binaries with
`-g -O1 -fsanitize=address,undefined -fno-omit-frame-pointer
-fno-sanitize-recover=undefined`: **744 passed, 0 failed**, no ASan, UBSan
or LeakSanitizer reports. One LSan finding during development was in the
harness itself (host buffers not freed) and was fixed in the harness.

## 4. Verified in QEMU

q35, `qemu64`, one CPU, 512 MiB, OVMF, QEMU 8.2.2 TCG. **Five consecutive
boots of `03eca90`, and three fresh boots of the hardened review tree,** (banner `build: 03eca90`): each runner exited 0 with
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

## 4a. Compatibility-mode SYSCALL: regression and mutation evidence

Regression workload `user/m4compat.c` (spawned by `m4-parent`) runs in ring 3
and far-returns into selector `0x2B`, then — only if that transfer succeeded
and stayed in user mode — executes a compat-mode `SYSCALL`. On the shipping
(fixed) tree, across three fresh boots, the `lretq` faults with `#GP`
(`proc: fault pid=34 vec=13 rip=0x400302 name=m4-compat`), the kernel
contains it, the process is reaped with reason FAULT, the parent confirms
`exit_info.reason == FAULT`, and `m4: compat rejected` is emitted. `M4_OK`
still prints; the kernel is healthy. The QEMU runner now requires the
`m4: compat rejected` marker in order.

A host-level regression is not applicable: the defect is a CPU mode/privilege
transition (segmentation, CPL, AMD compat-mode SYSCALL dispatch) that the host
harness, which simulates the CPU, does not model. The QEMU probe plus the
mutations below are the proof.

Mutations (each rebuilt and booted; sources restored and re-verified after):
- **A — restore the index-5 DPL3 descriptor, keep the CSTAR stub:** the probe
  now enters compat mode and its `SYSCALL` dispatches through CSTAR to the
  stub, producing the controlled `PANIC: compat-mode syscall rejected` on the
  kernel stack with kernel GS — not an uncontrolled jump. Proves (i) the
  descriptor removal is what makes the shipping path safe, and (ii) the stub
  is a correct, privilege-safe backstop.
- **B — restore the descriptor AND set CSTAR to 0 (reset/garbage state):**
  reproduces the original vulnerability exactly:
  `exception: vec=14 ... err=10 rip=0x0000000000000000 cs=8 rflags=2
  rsp=0x00000000007ffff0` → `PANIC: unhandled cpu exception`. The ring-0 CS,
  the RIP of 0, and the RSP still pointing at the user stack confirm the entry
  stub (stack switch, SWAPGS) was bypassed. Proves programming CSTAR matters
  and that relying on its reset value is unsafe.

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
make test             # 744 checks
make test-sanitize    # 744 checks under ASan/UBSan/LSan
make qemu             # repeat; expect "M4 acceptance passed (QEMU status 124)"
```

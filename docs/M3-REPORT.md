# TweakKernel M3 engineering report

Focused M3 scope: recoverable address-space operations and explicit native
ownership. The implementation checkpoint is
`4055ca189d0e4fee2ce0350293013f6040670eb7` on `develop/m3`.

1. **Baseline.** Exact M2 revision:
   `b2337888de5688129890fd36c287b5a447d7185c`, annotated `v0.3.0-m2`.
   The original `/home/kingtweak69/tweakkernel` checkout was clean on `main`.
   No newer source work existed. No baseline tag or history was moved.

2. **Branch.** `develop/m3`, developed in an isolated worktree. No push and no
   M3 tag. The original checkout stays on the frozen M2 commit.

3. **Scope implemented.** Anonymous VM reuse/protection, centralized checked
   user copies, explicit handle release, rights-narrowing port duplication,
   bounded reference ownership, recoverable allocation failures, and user
   fault isolation. Existing native semantics and M0–M2 tests are preserved.

4. **Architecture decisions.** Keep the established one-CPU/non-preemptible
   kernel model. Live map handles serve as the small bounded ownership
   registry; no competing VM allocator or new global lock. Hardware access
   stays in x86_64 code. Host tests substitute hardware seams at link time,
   not runtime branches. Compatibility policy remains above the native ABI.

5. **Syscalls.** Append CLOSE=16, PROTECT=17, DUP_PORT=18. Preserve calls 0–15
   and the ABI query value 2. CLOSE independently releases maps/ports/child
   observation. PROTECT atomically changes whole-map permissions under an
   immutable MANAGE right, enforcing W^X. DUP_PORT never adds rights.
   Contracts, errors and ownership are documented in `SYSCALLS.md`.

6. **Kernel objects.** Existing MAP, PORT and PROC types are hardened; no new
   object type. Port references are capped at 256; failed duplication unwinds
   its reference. Last-close destroys queued contents. Generations retire
   rather than wrap. Object slot indexes remain private.

7. **Process/thread lifecycle.** Closing a live child's observation handle
   detaches it; closing a zombie reclaims its record. Invalid/double closes
   fail. Allocation failure cannot proceed with a null address space. PID
   exhaustion cannot wrap into a valid new identity. Deferred-stack overflow
   is an invariant failure. No user thread API or multiple user threads were
   introduced; each process still owns one execution context. This was a
   deliberate sequencing choice, not a claim that thread support is complete.

8. **VM.** First-fit reuse in the existing 2 MiB window, zero-filled backing,
   checked page-granular operations, no leaf replacement, no supervisor-parent
   privilege upgrade, recoverable table OOM, and all-or-nothing protection.
   Leaf pages free on unmap/close. Intermediate tables, including partially
   constructed trees after OOM, remain charged until process exit.

9. **Synchronization/waits.** Block/wake and ownership changes remain within
   the IRQ-disabled UP window. The idle handoff is atomic `sti; hlt; cli`.
   Sleep uses elapsed ticks rather than a wrapping absolute deadline. A
   blocked receiver owns the reference that keeps its queue alive. No SMP
   locks, generic wait queue, cancellation or timeout API was added.

10. **IPC.** Checked copies now include delayed delivery. Port duplicates have
    independent lifetime and narrowed rights. Table/ref exhaustion rolls back.
    The M2 four-message/64-byte mailbox, nonblocking sender and receive-prefix
    truncation behavior are retained. These are mailboxes, not paired stream
    endpoints; sender death is not EOF. Arbitrary queued handle transfer is
    not implemented.

11. **Isolation.** Full-span permission validation precedes every syscall
    memory copy, with no partial write on validation failure. User-caused
    synchronous faults including divide error and #NM use normal process
    cleanup. FP/SIMD is explicitly disabled pending context ownership; it
    cannot silently share register state. Interrupt entry clears DF before C.
    Heap allocation size overflow fails cleanly.

12. **Tests added.** `test_m3.c`: 70 checks covering gaps, stale/generation-
    exhausted handles, rights, bounded references/queues, heap overflow and
    allocation recovery. `test_paging.c`: 55 checks using production paging
    and copy code, including root/intermediate OOM, balanced destruction,
    overlap rejection, atomic protect, wrong-CR3 and cross-page copy errors.
    Seven embedded M3 images exercise the native syscall and hardware paths.
    The M0–M2 host test source and user workloads were not weakened or edited.

13. **PASS — host totals.** `make -j4 test`: **272 passed, 0 failed** = original
    147 + M3 core 70 + M3 paging/copy 55. The untouched baseline was separately
    run first: 147 passed, 0 failed. Build uses freestanding C11 and
    `-Wall -Wextra -Werror`. Both new host binaries also pass with
    `-g -O1 -fsanitize=address,undefined -fno-omit-frame-pointer`: **125 passed,
    0 failed**, including LeakSanitizer. The initial sanitizer invocation
    could not run LSan under sandbox ptrace; the approved outside-sandbox run
    succeeded. This is not counted as a code failure or a skipped sanitizer.

14. **PASS — QEMU evidence.** Three consecutive final boots passed. Each
    wrapper returned 0 and printed `M3 acceptance passed (QEMU status 124)`.
    Each serial log contains exactly one `M3_OK TweakKernel 0.4.0-m3`, after
    M0, M1 and M2, with no panic, page leak, or M3 failure text. Machine:
    q35, qemu64, one CPU, 512 MiB, OVMF UEFI. QEMU timeout status 124 is expected
    after the kernel halts; the acceptance wrapper must return 0 and reject
    missing/out-of-order markers, panic, leak and failure text. The M3 marker
    is emitted only after successful parent exit, empty process records and
    balanced page accounting, after M0/M1/M2 evidence.

15. **Regressions found/fixed.** No observed M0–M2 regression. Corrected the
    pre-existing unreusable anonymous window, panic-on-table-OOM path,
    unchecked delayed copy, supervisor-parent upgrade/leaf overwrite paths,
    heap-size overflow, and the interrupt enable/halt gap. Review additionally
    exposed missing FP context isolation; explicit #NM containment is the
    bounded solution until FP save/restore exists. The QEMU log checker also
    avoids a grep/head broken-pipe diagnostic on longer logs.

16. **UNVERIFIED.** Physical hardware; multicore operation; alternative CPU
    models/firmware; every contained exception vector; full physical-memory
    exhaustion in a booted kernel; 64-bit timer wrap and every interrupt
    interleaving. Host tests inject page-table OOM, while QEMU exercises map,
    handle and port exhaustion. Host sanitizer evidence does not cover
    privileged code executing on the CPU.

17. **Known limitations.** One thread per process, no FP/SIMD execution, no TLS,
    no shared mappings, fixed image/stack/anonymous windows, no partial protect
    or inaccessible reservation mode, no generic cancellation/deadlines, no
    arbitrary handle transfer, and no TweakWin implementation. The kernel
    identity mapping remains executable. Intermediate tables live to process
    exit; the final halted kernel stack must remain allocated while in use.
    WAIT's inherited signed-status/error ambiguity remains documented for a
    future versioned result. Acceptance workloads are still embedded in the
    kernel's boot path. **BLOCKER: none for this explicitly bounded M3 scope.**
    These limits prevent claiming a production TweakWin-ready kernel.

18. **Recommended M4.** First-class multiple user threads with explicit
    execution-context/stack ownership, FP save/restore and TLS; coordinated
    process termination and cancellable waits; an extensible wait-result
    structure separating exit status from errors. Then expand native address
    reservations, shared-memory objects and user fault delivery. Keep all PE,
    Win32/NT and POSIX behavior in their userspace personalities.

## Reproducible validation

The test runs used `/tmp/tweakkernel-m3` before moving the worktree to its
permanent development location. Build products and logs are ignored and are
not committed. Run from the worktree root:

```sh
make -j4 test
make qemu
make qemu
make qemu
```

Sanitizer builds use the exact source lists `M3_CORE_SRCS` and `M3_PAGING_SRCS`
in the Makefile, adding `-g -O1 -fsanitize=address,undefined
-fno-omit-frame-pointer` to the host flags. `tests/stubs.c` supplies panic
reporting; the paging harness alone supplies simulated hardware and PMM.


Final serial evidence (all three runs):

```text
M1_OK TweakKernel 0.3.0-m2
M2_OK TweakKernel 0.3.0-m2
...
m3: lifecycle and faults
proc: exit pid=12 status=0 name=m3-parent
reap: pid=12 held=25 freed=25
M3_OK TweakKernel 0.4.0-m3
```

Each M3 protection-fault child freed exactly its accounted pages (RO/NX: 25;
divide/#NM: 23). The preserved serial and runner logs live in ignored
`build/evidence/`. Runs 2 and 3 identify implementation commit `4055ca1` in
the build banner; run 1 has identical runtime source but the inherited older
build-id header, refreshed before runs 2 and 3. Later report/header-comment
changes do not alter the tested runtime code.

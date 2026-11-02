# Tweak syscall ABI (M2)

This is the Tweak-native entry from ring 3. It is not a Linux syscall table
and not POSIX. Numbers 0 through 5 are the frozen M1 set. M2 appends 6
through 15 and does not renumber the earlier calls.

`TWEAK_SYS_ABI` returns `TWEAK_ABI_VERSION` (2). A negative `rax` is always
one of the `TWEAK_ERR_*` values. Zero and positive results are successes.

## Registers

`SYSCALL` from user code:

| Register | Role |
|---|---|
| `rax` | Call number |
| `rdi` | Argument 0 |
| `rsi` | Argument 1 |
| `rdx` | Argument 2 |
| `rcx` | Clobbered by the CPU. Receives the return RIP |
| `r11` | Clobbered by the CPU. Receives the user RFLAGS |

`rax` on return is `>= 0` for success, or a negative `TWEAK_ERR_*`:

| Value | Name | Meaning |
|---|---|---|
| -1 | `TWEAK_ERR_NOSYS` | Number is not in this table |
| -2 | `TWEAK_ERR_FAULT` | User pointer is not a canonical mapped user span |
| -3 | `TWEAK_ERR_INVAL` | Length, name, or argument rejected |
| -4 | `TWEAK_ERR_NOMEM` | No physical page, handle slot, port, or map window left |
| -5 | `TWEAK_ERR_BADH` | Handle is 0, negative, stale, wrong type, or from another process |
| -6 | `TWEAK_ERR_PERM` | The handle exists, but it does not have the required right |
| -7 | `TWEAK_ERR_AGAIN` | The port queue is full. Send does not block |

Returning to the same process uses `SYSRET` only when `user_resume_sysret_ok`
accepts the saved user RIP, CS, and RFLAGS: lower-half canonical RIP, user CS
`0x3B`, RFLAGS bit 1 set, IOPL 0, and NT, RF, VM, VIF, and VIP clear. Any
other resume, including a different process, uses `IRETQ` while the CPU is
still in the kernel. That avoids the Intel case where `SYSRET` raises #GP
after it has already dropped to ring 3. `SFMASK` clears TF, IF, DF, NT, and AC
for the kernel window. User RFLAGS, including IF, are restored.

`STAR[47:32]` is kernel CS `0x08`, so `SYSCALL` loads SS `0x10`.
`STAR[63:48]` is `0x28`, so `SYSRET` loads SS `0x33` and CS `0x3B`.

## Calls

| Number | Name | Arguments | Result |
|---|---|---|---|
| 0 | `TWEAK_SYS_DEBUG` | `rdi` user buffer, `rsi` length (1..256) | bytes written |
| 1 | `TWEAK_SYS_YIELD` | none | 0 when resumed |
| 2 | `TWEAK_SYS_EXIT` | `rdi` status | does not return |
| 3 | `TWEAK_SYS_MAP` | `rdi` length, at most 1 MiB | map handle, read and write rights |
| 4 | `TWEAK_SYS_HANDLE` | `rdi` map handle | user virtual base of that mapping |
| 5 | `TWEAK_SYS_TICKS` | none | PIT tick counter |
| 6 | `TWEAK_SYS_SLEEP` | `rdi` ticks, 0..1000 | 0. Zero returns immediately. Otherwise the task blocks |
| 7 | `TWEAK_SYS_SPAWN` | `rdi` name, `rsi` length, `rdx` port handle or 0 | process handle with wait right |
| 8 | `TWEAK_SYS_WAIT` | `rdi` process handle | child status. Blocks if the child is still alive |
| 9 | `TWEAK_SYS_ANON` | `rdi` length, `rsi` prot (`READ`/`WRITE`/`EXEC`) | map handle. Write plus execute is rejected |
| 10 | `TWEAK_SYS_UNMAP` | `rdi` map handle | 0. Requires the write right. Frees the leaves |
| 11 | `TWEAK_SYS_PORT` | none | port handle with send and receive rights |
| 12 | `TWEAK_SYS_SEND` | `rdi` port, `rsi` buffer, `rdx` length (1..64) | bytes queued, or `AGAIN` if the queue is full |
| 13 | `TWEAK_SYS_RECV` | `rdi` port, `rsi` buffer, `rdx` capacity (1..64) | bytes copied. Blocks when the queue is empty |
| 14 | `TWEAK_SYS_ABI` | none | `2` |
| 15 | `TWEAK_SYS_INHERIT` | none | port handle granted at spawn, or 0 |

`TWEAK_SYS_YIELD` is not what the acceptance boot uses to switch. Preemption
is the PIT. A blocked task is not selected by the scheduler. Sleep wakes from
the PIT. Receive wakes when a send queues a message for that port.

A process handle keeps the child as a zombie until wait. If the parent exits
or faults first, the kernel does not leave that zombie owned by the parent
slot. Live children are detached. Zombie children are cleared. The link is
checked against the parent pid, so a later process in the same slot is not
the parent. A detached child is reaped on its own exit.

## Handles and rights

Handles are process-local. The id is `(generation << 8) | slot`. Slot is
1..16 and generation starts at 1. Close bumps the generation, so a stale id
fails, as does id 0, a negative id, the wrong type, or the same numeric id in
another process table. The kernel does not return a kernel pointer.

Rights are separate from page-table bits:

| Bit | Right | Used by |
|---|---|---|
| 1 | read | map handles |
| 2 | write | map handles, and required by unmap |
| 4 | send | port handles |
| 8 | receive | port handles |
| 16 | wait | process handles |

`TWEAK_SYS_MAP` still installs user, writable, NX pages in `0xA00000`–`0xC00000`
and only keeps the handle after every page is allocated. `TWEAK_SYS_ANON` uses
that same window. A failed attempt unmaps those pages and does not move the
cursor. Spawn only accepts the kernel image named `m2-child`. Any other name
returns `INVAL` and does not create a process. An optional port handle is
duplicated into the child with send only. The child reads that id with
`TWEAK_SYS_INHERIT`. A receive on a send-only handle returns `PERM`.

## Blocking

Sleep, receive, and wait set the process to `BLOCKED` and leave the run
queue. The idle loop halts with interrupts on when every live process is
blocked, so the PIT can wake a sleeper. Send never blocks. A full port queue
returns `AGAIN`. An empty receive blocks until a send copies the message into
a kernel buffer. The bytes are copied into the receiver's user buffer only
after that process's address space is current.

Exit and a contained user fault free the user address space, close handles,
and defer the kernel stack until the CPU has left it. If a parent is already
waiting, it is woken with the status and the process slot is reused. Otherwise
the slot stays a zombie until `TWEAK_SYS_WAIT`. A second wait on the closed
handle returns `BADH`.

## M3 additive extension (ABI 2)

M2's numbers, ABI query result `2`, and existing programs are preserved.
M3 appends calls; unknown calls still return NOSYS, permitting feature probes.
The old reports above describe M2. The image registry now also contains the
embedded M3 acceptance images; it is still not a general executable service.

| Number | Name | Arguments | Result |
|---|---|---|---|
| 16 | `TWEAK_SYS_CLOSE` | `rdi` handle | 0; release map, port reference, or child observation |
| 17 | `TWEAK_SYS_PROTECT` | `rdi` map handle, `rsi` permission bits | 0; change the entire owned mapping |
| 18 | `TWEAK_SYS_DUP_PORT` | `rdi` port handle, `rsi` rights subset | new independent port handle |

These calls use the same fixed 64-bit argument/result registers as M2, expose
no internal structures, and add no error codes. Unused registers are ignored.
All ids are process-local names: the same numeric id may name different
objects in different processes. A foreign numeric value never accesses the
other process's table; it either fails or names the caller's own object.

**CLOSE:** zero, negative, wrong-generation and already-closed ids return BADH.
Closing a map releases all of its pages even if it was created read-only.
Legacy UNMAP still requires the immutable WRITE right for compatibility.
Closing a live process handle detaches the child; it does not terminate it.
Closing a zombie process handle reaps it without returning its status.
A port remains usable through other duplicates until its last reference closes;
then all queued messages are discarded. Closing the inherited handle also
makes INHERIT return 0. Closing never blocks. Process handles are unique;
there is no generic duplication operation.

**PROTECT:** requires a map handle with MANAGE (bit 32). All M3 MAP and ANON
allocations grant MANAGE at creation; it does not change during protection.
Permission bits are READ=1, WRITE=2, EXEC=4. Zero, unknown bits, and W+X return
INVAL. On x86_64 WRITE or EXEC also implies readable memory, as in M2 ANON.
There is no no-access mode or partial-range protect in M3. Every leaf is
validated before mutation; missing mappings return FAULT with no permission
change. Contents and addresses are preserved. Rights do not change when page
permissions change: MANAGE explicitly authorizes RW↔RX and read-only
transitions. Read-only creation still lacks legacy UNMAP's WRITE right; use
CLOSE to release it. Port and process handles return BADH.

**DUP_PORT:** only port handles are accepted (otherwise BADH). The rights mask
must be a nonempty subset of the source's immutable SEND=4/RECV=8 mask; zero,
unknown bits, high bits, or attempted amplification return PERM. A full table
or exhausted reference budget returns NOMEM without installing a handle or
leaking a reference. Closing either handle does not invalidate the other.
Spawn continues to grant SEND only, including when the source is a duplicate.
There is no transfer of arbitrary handles inside messages.

**Copies and queues:** invalid user ranges return FAULT before copying any
bytes. Zero-length DEBUG remains FAULT; SEND/RECV lengths outside 1..64 remain
INVAL. Queue capacity remains four messages, SEND remains nonblocking, and
RECV retains M2's truncation contract: a smaller buffer consumes the message
and returns the copied prefix. These are shared mailboxes, not paired stream
endpoints; loss of another sender is not EOF and does not cancel a receiver.
A receiver owns its reference throughout blocking, preventing destruction of
its wait object. Delayed delivery revalidates the destination on resume.
Future cancellation, receive deadlines, and peer-closure semantics require
separate explicit native contracts.

**Execution:** ABI 2 user programs currently use scalar general registers only.
FP/SIMD instructions terminate the process through a contained #NM until
context-save/restore support is implemented. Divide faults are likewise
contained. WAIT preserves the M2 signed status contract, including -1 for a
faulted child; negative child statuses remain ambiguous with syscall errors.
A future versioned wait-result structure should separate these domains.

## M4 additive extension (still ABI 2)

`TWEAK_SYS_ABI` keeps returning `2` (the M2 and M3 programs assert it).
M4 appends calls 19–47; 0–18 keep their numbers and contracts, except where
noted under "Changed behaviour" below. Feature presence is probed with
`ABI_INFO` or by NOSYS for unknown numbers.

### Registers

Arguments 0–2 stay in `rdi`, `rsi`, `rdx`. Arguments 3–5 are `r10`, `r8`,
`r9` (SYSCALL clobbers `rcx`). Calls with three or fewer arguments ignore the
extra registers, so old programs are unaffected. A blocked or resumed thread
returns through IRETQ with every other register preserved.

### New error

| Value | Name | Meaning |
|---|---|---|
| -8 | `TWEAK_ERR_STATE` | The object or range exists but its state forbids the call: still running (EXIT_INFO), already dead (TERMINATE), range already in use (fixed VM/section placement), W^X alias conflict, semaphore limit, not in an exception |

### Calls

| Number | Name | Arguments | Result |
|---|---|---|---|
| 19 | `THREAD_CREATE` | entry, stack, arg, flags (0), fs_base, gs_base | thread handle (WAIT, QUERY, MANAGE) |
| 20 | `THREAD_EXIT` | status | does not return |
| 21 | `THREAD_SELF` | – | caller's TID |
| 22 | `TLS_SET` | which (0 FS, 1 GS), base | 0 |
| 23 | `TLS_GET` | which | current base |
| 24 | `WAIT_ONE` | handle, timeout ticks | 0, or `TWEAK_WAIT_TIMEOUT` (0x102) |
| 25 | `WAIT_ANY` | pointer to i64 handles, count 1..8, timeout | index of the satisfying handle, or 0x102 |
| 26 | `EVENT_CREATE` | flags (1 manual-reset, 2 initially set) | event handle (WAIT, SIGNAL, QUERY) |
| 27 | `EVENT_SET` | event | previous state (0/1) |
| 28 | `EVENT_RESET` | event | previous state |
| 29 | `SEM_CREATE` | initial, max (1..0x7FFFFFFF) | semaphore handle (WAIT, SIGNAL, QUERY) |
| 30 | `SEM_RELEASE` | semaphore, count | previous count; STATE if it would exceed max |
| 31 | `HANDLE_DUP` | handle, rights, target process handle or 0 | new handle in the target (or caller) |
| 32 | `HANDLE_INFO` | handle | `(type << 32) | rights` |
| 33 | `EXIT_INFO` | process/thread handle, buffer, buffer size (≥ 32) | 0; writes `TweakExitInfo` |
| 34 | `PROCESS_SELF` | – | caller's PID |
| 35 | `PROCESS_TERMINATE` | process handle (MANAGE), status | 0, or does not return for self |
| 36 | `VM_RESERVE` | base or 0, size, prot, flags (1 = also commit) | base address |
| 37 | `VM_COMMIT` | address, size (≤ 16 MiB), prot | 0 |
| 38 | `VM_DECOMMIT` | address, size | 0 |
| 39 | `VM_RELEASE` | reservation base | 0 |
| 40 | `VM_PROTECT` | address, size, prot | previous protection of the first page |
| 41 | `VM_QUERY` | address, buffer, buffer size (≥ 48) | 0; writes `TweakVmInfo` |
| 42 | `SECTION_CREATE` | size (≤ 4 MiB), flags (0) | section handle (READ, WRITE, EXEC, QUERY) |
| 43 | `SECTION_MAP` | section, base or 0, prot, offset, size or 0 | view base address |
| 44 | `SECTION_UNMAP` | view base | 0 |
| 45 | `EXC_HANDLER` | entry or 0 | previous entry |
| 46 | `EXC_RETURN` | record pointer, action (0 continue, 1 terminate) | resumes the record context; errors return to the handler |
| 47 | `ABI_INFO` | which: 0 version (2), 1 syscall count (48), 2 feature bits | value |

Waits take `TWEAK_WAIT_INFINITE` (all ones) for no timeout and 0 to poll.
Timeouts count PIT ticks (100 Hz). Waitable handle types and the right they
need: PROC, THREAD, EVENT, SEMAPHORE with WAIT; PORT with RECV (a port is
signaled while a message is queued; waiting does not dequeue).

### Fixed-width structures

All structures are little-endian, naturally aligned, and versioned by size.
The kernel writes exactly the v1 size and rejects smaller buffers.

```c
typedef struct {            /* EXIT_INFO, 32 bytes */
    u32 size;               /* 32 */
    u32 reason;             /* 1 normal, 2 fault, 3 killed */
    i64 status;             /* 32-bit exit code, sign-extended; -1 for faults */
    u64 detail;             /* fault vector for reason 2 */
    u64 id;                 /* PID or TID */
} TweakExitInfo;

typedef struct {            /* VM_QUERY, 48 bytes */
    u64 base, size;         /* page and run of identical state/protection */
    u64 region_base, region_size;
    u32 state;              /* 1 free, 2 reserved, 3 committed */
    u32 prot;               /* 0 none, 1 R, 3 RW, 5 RX */
    u32 type;               /* 0 none, 1 fixed legacy, 2 private, 3 section view */
    u32 reserved;
} TweakVmInfo;

typedef struct {            /* user exception record, 192 bytes, version 1 */
    u32 size, version;
    u64 vector, error_code, fault_address;
    u64 rip, rsp, rflags;
    u64 rax, rbx, rcx, rdx, rsi, rdi, rbp;
    u64 r8, r9, r10, r11, r12, r13, r14, r15;
    u64 reserved[2];
} TweakExceptionRecord;
```

### Contracts

**Threads.** Entry must be a nonzero canonical user address; the stack is
the initial RSP (canonical user, 8-byte aligned; the runtime decides how much
memory backs it and what return address sits there); `arg` arrives in
`rdi`; all other GPRs are zero; RFLAGS is 0x202; FS/GS bases are the given
values or 0; FP state is the fixed initial image. Flags other than 0 are
INVAL. A process has at most 16 live threads (NOMEM). THREAD_EXIT of the
last thread is a process exit with that status. Exit statuses are 32-bit and
sign-extended. A handle to a terminated thread stays valid and signaled;
the record is freed when the last handle closes.

**TLS.** FS and GS bases are per-thread, must be canonical user addresses
(INVAL otherwise) and are preserved across every switch. TLS_GET reads the
live value, which user code can change itself only by loading a segment
selector. The kernel never interprets either base.

**Waits.** Satisfaction happens at signal time in FIFO order; auto-reset
events and semaphores are consumed by exactly one satisfied wait. A waiter
keeps a reference to each waited object, so closing a handle in another
thread never frees an object being waited on. A thread killed while waiting
releases those references. Wait-all is not provided.

**Duplication.** Rights must be a nonzero subset of the source rights
(PERM otherwise, including bits above 31). Source must be a live object
handle in the caller's table (BADH otherwise; MAP handles are BADH). With a
target, the target handle must be a PROC handle with MANAGE (PERM) naming a
live process (STATE). A full target table returns NOMEM and installs nothing.
Duplicated process handles do not change WAIT/CLOSE semantics: each closes
or reaps only its own reference.

**Process termination.** PROCESS_TERMINATE stops every thread of the target,
including blocked ones, then follows the documented teardown order. The
target's exit reason is KILLED with the given 32-bit status. Terminating a
process that is already dead is STATE.

**VM.** Base addresses must be page-aligned (INVAL); sizes round up to
pages. Allowed range is `[0x10000, 0x7FFFFFFF0000)`; the legacy windows
`0x400000`–`0x800000` and `0xA00000`–`0xC00000` are fixed regions (STATE on
overlap for placement, INVAL for COMMIT/DECOMMIT/PROTECT/RELEASE). A range
that is not inside one reservation is FAULT. Protections: 0 none, 1 R, 3 RW,
5 RX (4 X is accepted and reported as RX); 6/7 INVAL. PROTECT requires every
page committed (FAULT, nothing changed). The table holds 64 regions per
process including the two fixed ones (NOMEM). Kernel copies refuse
inaccessible and uncommitted pages with FAULT.

**Sections.** Frames are allocated and zeroed at creation. Mapping needs
READ, plus WRITE for a writable view and EXEC for an executable one.
`size` 0 maps from `offset` to the end. A section cannot have a writable
and an executable view at the same time anywhere (STATE). VM_PROTECT and
VM_RELEASE on a view are INVAL; use SECTION_UNMAP. Views keep the section
alive after its handles close.

**Exceptions.** Delivery happens for the contained vectors (`#DE #DB #BP #OF
#BR #UD #NM #TS #NP #SS #GP #PF #MF #AC #XM`) when the process has a handler
and the thread is not already in it. The record is placed at
`(rsp - 128 - 192) & ~15` with a zero return slot below it; the handler
starts with `rsp = record - 8`, `rdi = record`, RFLAGS 0x202. EXC_RETURN with
CONTINUE validates the record (size 192, version 1, RIP nonzero canonical
user, RSP canonical user) and restores all GPRs, forcing CS/SS to user and
RFLAGS to `(rflags & 0x240DD5) | 0x202`; invalid records return INVAL to the
handler. TERMINATE ends the process with status -1, reason FAULT. A fault in
the handler or an unwritable stack terminates the process.

### Changed behaviour (intentional, documented)

* **FP/SIMD.** M3 trapped all FP with a contained `#NM`. M4 gives each thread
  real x87+SSE state; FP instructions now execute. AVX remains unavailable
  (`#UD`). FP exceptions (`#MF`, `#XM`) are contained faults.
* **Interrupt GS handling.** Interrupt entry from ring 3 now swaps GS like
  SYSCALL does. User-visible effect: a user GS base set through TLS_SET is
  honoured; previously user GS was always 0.
* **SPAWN rights.** The returned process handle carries WAIT plus QUERY and
  MANAGE. WAIT/CLOSE behaviour is unchanged.
* **Blocked-wait ownership.** RECV and WAIT now hold their own reference to
  the port/process while blocked (previously implied by single threading).

## M5 additive extension (still ABI 2)

`TWEAK_SYS_ABI` still returns `2`; the fixed-width structures below are all
new (no M0–M4 layout changed). M5 appends calls 48–70; 0–47 keep their
numbers and contracts. `ABI_INFO(1)` now returns 71 (the syscall count),
and `ABI_INFO(2)` adds the feature bits `HANDLE_GROWTH (1<<10)`,
`WAIT_ALL (1<<11)`, `MUTEX (1<<12)`, `SUSPEND (1<<13)`, `CONTEXT (1<<14)`,
`APC (1<<15)`, `NAMESPACE (1<<16)`, `IMAGE_SECTION (1<<17)`,
`FILE (1<<18)`, `COMPLETION (1<<19)`.

### New handle types and rights

Handle types: MUTEX 8, FILE 9, COMPLETION 10, DIRECTORY 11. New rights:
SUSPEND 512, CONTEXT 1024, ALERT 2048 (`RIGHTS_ALL` is now `0xFFF`). MANAGE on
a thread handle implies SUSPEND, CONTEXT and ALERT and can be narrowed to
any of them; it never widens a handle that was already narrowed.

### Handle ids and growth

Process handle tables still start at 16 slots with the exact M1–M4 id layout
`(generation << 8) | slot` for slots 1–255. HANDLE_LIMIT raises a process's
own ceiling (up to 4096); the table then grows on the heap on demand. Ids
for slots ≥ 256 additionally carry the high slot bits in id bits 32–39, so
every old id keeps working and no id is ever reused across a close.

### New results

Waits add `TWEAK_WAIT_ABANDONED` (`0x80`, added to the index/0 result when a
satisfied mutex was abandoned) and `TWEAK_WAIT_IO_COMPLETION` (`0xC0`, an
alertable wait ended to deliver a user APC).

### Calls

| Number | Name | Arguments | Result |
|---|---|---|---|
| 48 | `HANDLE_LIMIT` | new limit or 0 to query | previous limit |
| 49 | `WAIT_MULTIPLE` | i64 handles, count 0..8, timeout, flags (1 ALL, 2 ALERTABLE) | index, 0 for wait-all, `0x102`, or `0xC0` |
| 50 | `MUTEX_CREATE` | flags (1 = create owned) | mutex handle (WAIT, QUERY) |
| 51 | `MUTEX_RELEASE` | mutex | previous recursion count; PERM if not the owner |
| 52 | `THREAD_SUSPEND` | thread handle | previous suspend count |
| 53 | `THREAD_RESUME` | thread handle | previous suspend count |
| 54 | `THREAD_TERMINATE` | thread handle (MANAGE), status | 0, or does not return for self-last |
| 55 | `THREAD_GET_CONTEXT` | thread (CONTEXT), buffer, size (≥ 1024) | 0; writes `TweakThreadContext` |
| 56 | `THREAD_SET_CONTEXT` | thread (CONTEXT), buffer, size | 0; target must be suspended unless self |
| 57 | `APC_DISPATCHER` | user entry or 0 | previous entry |
| 58 | `APC_QUEUE` | thread (ALERT), routine, arg0, arg1, arg2 | 0 |
| 59 | `APC_RETURN` | record pointer | resumes the interrupted context |
| 60 | `NS_CREATE` | name, len, class, flags (1 OPEN_IF_EXISTS), a0, a1 | handle; STATE on collision |
| 61 | `NS_OPEN` | name, len, class, rights | handle; BADH if absent/wrong class |
| 62 | `FILE_CREATE` | initial size, capacity (≤ 1 MiB) | file handle (READ, WRITE, QUERY) |
| 63 | `FILE_READ` | file (READ), buffer, len, offset | bytes read (0 at/after EOF) |
| 64 | `FILE_WRITE` | file (WRITE), buffer, len, offset | bytes written; NOMEM past capacity |
| 65 | `FILE_QUERY` | file (QUERY), buffer (≥ 16) | 0; writes `TweakFileInfo` |
| 66 | `COMPLETION_CREATE` | – | completion handle (WAIT, SIGNAL, QUERY) |
| 67 | `COMPLETION_POST` | completion (SIGNAL), key, status, info | 0; AGAIN when full |
| 68 | `COMPLETION_GET` | completion (WAIT), buffer (≥ 32), timeout | 0 and dequeues; `0x102` on timeout |
| 69 | `IO_SUBMIT` | `TweakIoRequest` pointer | request id; posts a completion |
| 70 | `IO_CANCEL` | completion (SIGNAL), request id | STATE (synchronous backend: nothing to cancel) |

Classes for NS_CREATE/NS_OPEN and IO_SUBMIT.op: event 4, semaphore 5,
section 6, mutex 7; IO read 1, write 2.

### Fixed-width structures (all little-endian, size-versioned)

```c
typedef struct { u32 size, version, flags, reserved0;   /* THREAD CONTEXT, 1024 bytes */
    u64 rip, rsp, rflags;
    u64 rax,rbx,rcx,rdx,rsi,rdi,rbp, r8,r9,r10,r11,r12,r13,r14,r15;
    u64 fs_base, gs_base, xstate_mask, reserved1[3];
    u8 fxsave[512];   /* FXSAVE64 layout: x87, MXCSR, XMM0-15 */
    u8 ymm_hi[256];   /* YMM0-15 bits 255:128, present only when AVX is enabled */
    u8 reserved2[48];
} TweakThreadContext;                       /* groups: CONTROL 1, INTEGER 2, SEGMENTS 4, FLOATING 8, XSTATE 16 */

typedef struct { u32 size, version; u64 routine, args[3];   /* APC RECORD, 208 bytes */
    u64 rip, rsp, rflags; u64 rax..r15; u64 reserved[3]; } TweakApcRecord;

typedef struct { u64 size, capacity; } TweakFileInfo;                 /* 16 bytes */
typedef struct { u64 key; i64 status; u64 info, reserved; } TweakIoCompletion;  /* 32 bytes */
typedef struct { u32 size, version, op, flags;                        /* IO REQUEST, 64 bytes */
    i64 file, completion; u64 buffer, length, offset, key; } TweakIoRequest;
```

### Contracts (security-relevant)

* **Context.** All user register state (EXC_RETURN, APC_RETURN,
  SET_CONTEXT) flows through one validator: RIP nonzero canonical user, RSP
  canonical user, CS/SS forced to user, RFLAGS reduced to the user-owned bits
  with IF set (IOPL/NT/RF/VM/VIF/VIP cleared). FP images are rejected if they
  carry MXCSR bits outside the CPU's mask (so FXRSTOR/XRSTOR cannot #GP in the
  kernel); AVX state is refused unless AVX is enabled. A thread other than the
  caller must be suspended before its context is set.
* **APCs.** The kernel never runs the callback; it writes a record on the
  thread's user stack and enters the process's dispatcher, exactly like
  exception delivery. A queued APC wins over signaled objects in an alertable
  wait and consumes nothing. An unwritable stack terminates the process.
* **Mutexes.** Owned by a thread, recursive to a bounded count (STATE at the
  ceiling, never a self-deadlock), released only by the owner (PERM
  otherwise); a thread or process that dies owning one abandons it, reported
  once to the next acquirer.
* **Image sections.** `SECTION_CREATE` flag IMAGE makes W^X per page rather
  than per object, so disjoint ranges may be RW and RX at once while no page
  is ever both; ordinary sections keep the M4 object-level rule.
* **Namespace.** Global, flat, case-sensitive; names 1–63 bytes of printable
  ASCII; a name holds no reference and vanishes with the object, so a lookup
  is never stale and an id is never resurrected.

## M6 additive extension (still ABI 2)

What a full-screen terminal emulator needs: the screen, the keyboard, a
terminal channel to the program it runs, and a way to hand that channel to
the program. `ABI_INFO(SYSCALLS)` is 81; features add `FB` (bit 20),
`INPUT` (21), `TERM` (22) and `SPAWN_EX` (23). Handle types: `FB` 12,
`INPUT` 13, `TERM` 14. `VM_QUERY` reports a mapped framebuffer as type
`DEVICE` (4).

| # | Name | Arguments | Result |
| --- | --- | --- | --- |
| 71 | `FB_ACQUIRE` | `TweakFbInfo *out` | FB handle (QUERY, MANAGE) |
| 72 | `INPUT_OPEN` | | INPUT handle (READ, WAIT, QUERY) |
| 73 | `INPUT_READ` | handle, buf, len | bytes, or AGAIN when empty |
| 74 | `TERM_CREATE` | `i64 out[2]` | 0; `out` = {host, client} |
| 75 | `TERM_READ` | handle, buf, len | bytes; 0 = EOF (client); AGAIN; STATE = peer gone |
| 76 | `TERM_WRITE` | handle, buf, len | bytes (may be partial); AGAIN when full; STATE = peer gone |
| 77 | `TERM_CONTROL` | handle, op, arg | 0, or the events for `TAKE_EVENTS` |
| 78 | `TERM_QUERY` | handle, `TweakTermInfo *` | 0 |
| 79 | `SPAWN_EX` | name, len, `const i64 *handles`, count ≤ 4 | PROC handle |
| 80 | `INHERIT_EX` | index | the child's copy of `handles[index]`, or BADH |

```c
typedef struct { u64 va, size; u32 width, height, stride, format; } TweakFbInfo;  /* 32 bytes */
typedef struct { u16 cols, rows; u32 mode, events, in_used, out_used,
                 peer_open, side, reserved; } TweakTermInfo;                    /* 32 bytes */
```

`format` is the UEFI GOP pixel format: 0 = bytes R,G,B,x (a `u32` pixel is
`0x00BBGGRR`), 1 = bytes B,G,R,x (`0x00RRGGBB`). `stride` is in pixels.

### Contracts

* **Framebuffer.** One owner at a time (`STATE` otherwise, and when there is
  no linear framebuffer). The mapping is a device region: read/write,
  no-exec, never a `VM_*` target; `SECTION_UNMAP(base)` removes it. The
  frames belong to the display and are never freed. The mapping and the
  handle each hold a reference, so ownership ends when both are gone
  (process exit does both). While owned, the kernel console draws nothing
  (serial keeps logging); on release it clears the screen and resumes.
* **Keyboard.** One opener at a time; opening flushes keys nobody was
  listening for. Bytes are raw PS/2 scancode set 1 (controller translation
  on), queued by IRQ1 into a 512-byte ring; overflow drops the newest bytes.
  Signaled while bytes are queued. Decoding is the reader's job.
* **Terminal channel.** IN (host to client) holds 4 KiB, OUT (client to
  host) 16 KiB; one call moves at most 4 KiB. Nothing blocks: `AGAIN` means
  wait on the handle. An end is signaled when it can read, when its peer has
  closed, when its last write returned `AGAIN` and room has appeared (until a
  write succeeds), and — client end — while control events or an EOF are
  pending. Delivered bytes are wiped from kernel memory (they may be a
  password). Host controls: `INTERRUPT` (1; also discards queued IN),
  `SUSPEND` (2), `EOF` (3; the client's next read of an empty IN returns 0
  once), `RESIZE` (4; `arg = cols | rows << 16`, both nonzero). Client
  controls: `SET_MODE` (16; `HIDDEN_INPUT` = 1 says input is not being
  echoed), `TAKE_EVENTS` (17; returns and clears `INTERRUPT` 1, `SUSPEND` 2,
  `RESIZE` 4). The other side's controls are `PERM`. There is no line
  discipline: echo and line editing are the client program's.
* **SPAWN_EX.** Validates every handle (any type but legacy MAP) before
  creating anything; each is duplicated into the child with the rights the
  parent holds. All or nothing. `INHERIT_EX` is `BADH` past the count or
  once the child closed that handle.

## M7 additive extension (still ABI 2): device handles

Drivers are ordinary processes (see `DRIVERS.md`). A driver claims one PCI
function and gets exactly that function's resources: its register windows,
its interrupts, and DMA memory that the IOMMU lets that device (and nothing
else) reach. New handle type `HANDLE_DEVICE` (15).

| # | Call | Arguments | Result |
|---|---|---|---|
| 81 | `DEVICE_LIST` | `TweakDeviceInfo *out, max` | number of functions (fills up to `max`) |
| 82 | `DEVICE_CLAIM` | `address` (`seg << 16 \| bus << 8 \| dev << 3 \| fn`) | device handle (READ, WRITE, MANAGE, QUERY) |
| 83 | `DEVICE_CONFIG` | `h, offset, width \| TWEAK_CONFIG_WRITE (0x100), value` | value read, or 0 for a write |
| 84 | `DEVICE_MAP_REGION` | `h, bar, flags (TWEAK_MAP_WC = 1), TweakRegionInfo *out` | 0 |
| 85 | `DEVICE_IRQ` | `h, index, event handle (0 = unbind)` | the CPU vector used |
| 86 | `DMA_ALLOC` | `h, bytes, flags (TWEAK_DMA_DEVICE_READONLY = 1), TweakDmaInfo *out` | 0 |
| 87 | `DMA_FREE` | `h, iova` | 0 |
| 88 | `DEVICE_RESET` | `h` | 0, or `NOSYS` without function-level reset |

```c
typedef struct { u64 size; u32 index; u32 flags; } TweakDeviceBar;   /* flags: 1 mem32, 2 mem64, 3 io; 0x10 prefetchable */
typedef struct {
    u32 address; u16 vendor, device;
    u8 class_code, subclass, prog_if, revision;
    u16 msix_count; u8 msi, claimed;      /* claimed: owned, or never claimable */
    u32 bar_count, config_size;
    TweakDeviceBar bar[6];
} TweakDeviceInfo;                                                     /* 120 bytes */
typedef struct { u64 va, size; } TweakRegionInfo;                      /* 16 bytes */
typedef struct { u64 va, iova, size; } TweakDmaInfo;                   /* 24 bytes */
```

### Contracts

* **Claiming.** Exclusive (`STATE` while owned). Only endpoints: bridges,
  host bridges and the IOMMU are never claimable (`STATE`). Refused (`STATE`)
  when the machine has no IOMMU, because a claimed device could otherwise
  DMA anywhere. Claiming moves the function into a new IOMMU domain, masks
  its MSI-X entries, and enables memory decoding and bus mastering with
  INTx off.
* **Config space.** Reads anywhere inside the function's config space (4 KiB
  with ECAM, 256 bytes otherwise), widths 1/2/4, naturally aligned
  (`INVAL`). Writes are `PERM` for the standard header from 0x10 (BARs,
  ROM, interrupt line/pin) and for the MSI and MSI-X capabilities. The
  command register keeps only I/O, memory, bus master, parity, SERR and
  INTx-disable; status bits are write-1-to-clear.
* **Register windows.** Memory BARs of at least a page; uncached, or
  write-combining for prefetchable BARs (`INVAL` otherwise). A device region
  as in M6: read/write, no-exec, removed with `SECTION_UNMAP(va)`. The pages
  holding the MSI-X table and PBA are left unmapped (touching them faults):
  only the kernel programs interrupt messages.
* **Interrupts.** `index` is an MSI-X entry (or 0 for MSI). The event needs
  `SIGNAL`; the device holds a reference to it while bound. Each interrupt
  sets the event (auto-reset events wake one waiter). Rebinding replaces the
  old binding. Needs an APIC (`INVAL` otherwise). No INTx.
* **DMA.** Zeroed, pinned memory (a section, so at most 4 MiB), mapped in
  the caller read/write and in the device's domain at `iova` (from 256 MiB
  up, with an unmapped guard page after each buffer), device-writable unless
  `TWEAK_DMA_DEVICE_READONLY`. At most 16 per device. `DMA_FREE` revokes the
  device's access (IOTLB invalidated before it returns); the caller's view
  stays until `SECTION_UNMAP`.
* **Reset.** Function-level reset when the function supports it; the
  standard header is restored and bound interrupts reprogrammed.
* **Release.** The device lives while its handle or a register-window
  mapping does. On release the kernel masks its interrupts and frees their
  vectors, stops bus mastering, resets it (FLR when supported), blocks it in
  the IOMMU, and only then unpins its DMA memory.


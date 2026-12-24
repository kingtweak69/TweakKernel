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
| 5 | `TWEAK_SYS_TICKS` | none | time since boot in 10 ms units (since 0.22.1 from `CLOCK_NS`) |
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
| 25 | `WAIT_ANY` | pointer to i64 handles, count 1..64, timeout | index of the satisfying handle, or 0x102 |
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
page committed (FAULT, nothing changed). The table holds 256 regions per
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
| 49 | `WAIT_MULTIPLE` | i64 handles, count 0..64, timeout, flags (1 ALL, 2 ALERTABLE) | index, 0 for wait-all, `0x102`, or `0xC0` |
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
| 114 | `NS_PUBLISH` | handle (event, semaphore, mutex, section; QUERY), name, len | 0: the unnamed object now has that name; STATE if it or the name is taken (0.22.1) |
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

## M7 additive extension (still ABI 2)

`TWEAK_SYS_ABI` still returns `2`. M7 appends calls 71–78; 0–70 keep their
numbers and contracts. `ABI_INFO(1)` returns 79, and `ABI_INFO(2)` adds
`STORAGE (1<<20)` (volumes, `FS_OPEN`, `FS_READDIR`) and `PE_IMAGE (1<<21)`
(`IMAGE_*`, `PROCESS_CREATE_IMAGE`).

### New errors

| Value | Name | Meaning |
|---|---|---|
| -9 | `TWEAK_ERR_NOENT` | The volume, path component or directory entry does not exist |
| -10 | `TWEAK_ERR_NOTSUP` | Well-formed input the kernel deliberately does not run: a 32-bit PE32 image, or a PE for another machine |
| -11 | `TWEAK_ERR_IO` | A device read failed, or a volume's metadata contradicts itself (bad cluster chain, entry outside the volume) |

### Calls

| Number | Name | Arguments | Result |
|---|---|---|---|
| 71 | `VOLUME_INFO` | volume index, buffer, size (≥ 64) | 0; writes `TweakVolumeInfo`, then (size ≥ 72) the free bytes as a u64, 0 on FAT; NOENT past the last volume |
| 72 | `FS_OPEN` | volume, path, length (1..260), flags (0) | file handle (READ, QUERY); INVAL for a directory |
| 73 | `FS_READDIR` | volume, directory path, length (0..260, 0 = root), index, buffer, size (≥ 272) | 1 and writes `TweakDirEntry`; 0 past the end |
| 74 | `IMAGE_CREATE` | file handle (READ), from either backend | image section handle (READ, EXEC, QUERY) |
| 75 | `IMAGE_QUERY` | image (QUERY), buffer, size (≥ 64) | 0; writes `TweakImageInfo` |
| 76 | `IMAGE_MAP` | image (READ+EXEC), base or 0, flags (0) | base of a private, relocated copy |
| 77 | `IMAGE_UNMAP` | base returned by IMAGE_MAP | 0 |
| 78 | `PROCESS_CREATE_IMAGE` | exe image (READ+EXEC), name, length (1..15), loader image or 0, flags (0) | process handle (WAIT, QUERY, MANAGE) |

Existing file calls work on volume files: `FILE_READ` streams through the
FAT driver (the whole destination is validated before any device I/O),
`FILE_QUERY` reports size = capacity = the file size, `FILE_WRITE` is PERM
(volumes are mounted read-only), and `IO_SUBMIT` reads complete
synchronously as for RAM files.

### Structures

```c
typedef struct { u32 size, version, fs_type, flags;   /* VOLUME_INFO, 64 bytes */
    u64 sectors, cluster_bytes; u32 device, partition; char label[24]; } TweakVolumeInfo;
    /* fs_type 12/16/32; flags 1 = READONLY; partition is the 1-based table index, 0 = whole disk */

typedef struct { u32 size, attr; u64 file_size; char name[256]; } TweakDirEntry;  /* 272 bytes */
    /* attr is the FAT attribute byte (0x10 directory); name is UTF-8 */

typedef struct { u32 size, version; u64 image_base, image_size,   /* IMAGE_QUERY, 64 bytes */
    stack_reserve, stack_commit; u32 entry_rva, flags;
    u16 subsystem, sections, characteristics, dll_characteristics; u32 reserved; } TweakImageInfo;
    /* flags: 1 DLL, 2 RELOCATABLE, 4 IMPORTS, 8 TLS, 16 CLR (.NET), 32 DELAY_IMPORTS */
```

`VM_QUERY` reports a mapped image as type `IMAGE (4)`.

### Contracts

* **Paths.** Relative to the volume root; `\` and `/` both separate; empty
  components and `.` are skipped; matching is case-insensitive for ASCII and
  exact otherwise, against the long name or the 8.3 alias. Paths are UTF-8
  (BMP only). Drive letters, prefixes and current directories are user-space
  policy. There is no access control between processes yet: any process may
  read any file on any volume.
* **Images.** `IMAGE_CREATE` accepts PE32+ for x86-64 only. It refuses a
  section that is both writable and executable, `SectionAlignment` below
  4 KiB, `SizeOfImage` above 256 MiB, more than 96 sections, and any header
  field that points outside the file or the image (INVAL). A PE32 or
  non-x86-64 image is NOTSUP. The image is laid out once into the section's
  frames at its preferred base and never modified afterwards.
* **Mapping.** `IMAGE_MAP` copies the image into private pages of the caller:
  headers READ, each section its own protection, gaps unmapped. Base 0 picks
  the preferred base if that range is free, else the lowest free 64 KiB-aligned
  range at or above `0x10000000`; a nonzero base must be 64 KiB aligned. Any
  base other than the preferred one applies the image's base relocations
  (DIR64 and HIGHLOW); an image without them is STATE there, and malformed
  relocations fail the whole map. `VM_PROTECT` works on image pages (so a
  loader can make the IAT writable and back), still never W+X; `VM_COMMIT`,
  `VM_DECOMMIT` and `VM_RELEASE` are INVAL on them. Imports, TLS, exception
  data and .NET metadata are recorded, not processed.
* **Processes.** `PROCESS_CREATE_IMAGE` refuses a DLL or an exe without an
  entry point (INVAL). Without a loader it refuses an exe with imports or a
  TLS directory (STATE): the kernel resolves neither. It maps the exe (and
  the loader, if given), reserves and commits a stack of the exe's
  `SizeOfStackReserve` (clamped to 64 KiB..8 MiB), and starts one thread with
  Windows x64 entry conventions: RSP ≡ 8 (mod 16), a null return address, and
  32 bytes of home space above it. Without a loader the thread starts at the
  exe's entry; with one it starts at the loader's entry with `rcx` = exe base
  and `rdx` = loader base (also `rdi`/`rsi`). The kernel never builds a PEB or
  TEB; that is the loader's job. The child is linked to the caller like a
  `SPAWN` child and counts toward the same process and thread limits.

## M8 additive extension (still ABI 2)

`TWEAK_SYS_ABI` still returns `2`. M8 appends calls 79–86; 0–78 keep their
numbers and contracts. `ABI_INFO(1)` returns 87, and `ABI_INFO(2)` adds
`SPAWN (1<<22)`, `PIPE (1<<23)`, `INPUT (1<<24)` and `DISPLAY (1<<25)`.
New handle types: PIPE 12 (either end), INPUT 13. `VM_QUERY` reports the
mapped framebuffer as type `DEVICE (5)`.

### Calls

| Number | Name | Arguments | Result |
|---|---|---|---|
| 79 | `PROCESS_SPAWN` | executable file (READ), `TweakSpawn` pointer, size (≥ 160) | process handle (WAIT, QUERY, MANAGE) |
| 80 | `PIPE_CREATE` | pointer to `i64[2]` | 0; writes {read end (READ, WAIT, QUERY), write end (WRITE, WAIT, QUERY)} |
| 81 | `PIPE_READ` | read end (READ), buffer, length | bytes; 0 at EOF (empty and no writer); AGAIN when empty |
| 82 | `PIPE_WRITE` | write end (WRITE), buffer, length | bytes written (may be partial); AGAIN when full; STATE when no reader is left |
| 83 | `INPUT_OPEN` | device (0 = keyboard) | input handle (READ, WAIT); NOENT for other devices |
| 84 | `INPUT_READ` | input (READ), buffer, max events (1..256) | events copied (0 when none are pending) |
| 85 | `DISPLAY_INFO` | buffer, size (≥ 32) | 0; writes `TweakDisplayInfo`; NOENT without a framebuffer |
| 86 | `DISPLAY_MAP` | flags (0) | base of the framebuffer mapped RW+NX; STATE while another process owns it |

### Structures

```c
typedef struct { u32 size, version, flags, nhandles;      /* PROCESS_SPAWN request, 160 bytes */
    u64 args, args_len, env, env_len;                       /* NUL-terminated strings back to back */
    i64 handles[8]; u32 rights[8]; char name[16]; } TweakSpawn;

typedef struct { u32 size, version; u64 pid, image_base, image_size, stack_base, stack_size;
    u32 argc, envc; u64 argv, envp;                         /* startup block, 176 bytes, read-only */
    u32 nhandles, flags; i64 handles[8]; u64 reserved[4]; } TweakStartup;

typedef struct { u16 usage; u8 pressed, mods; u32 time; } TweakKeyEvent;   /* 8 bytes */
    /* usage: USB HID keyboard page; mods: 1 shift, 2 ctrl, 4 alt, 8 gui, 16 caps lock */

typedef struct { u32 size, version, width, height, pitch, format; u64 bytes; } TweakDisplayInfo;
    /* format 1: a u32 pixel is 0x00RRGGBB; 2: 0x00BBGGRR */
```

### Contracts

* **Executables.** `PROCESS_SPAWN` loads a static ELF64 for x86-64 from any
  file: `ET_EXEC` at its link addresses, or a static PIE (`ET_DYN`) relocated
  to the lowest free 64 KiB-aligned base at or above `0x10000000` using its
  `R_X86_64_RELATIVE` relocations. It refuses an interpreter, `DT_NEEDED`,
  PLT or `DT_REL`/`DT_RELR` relocations, `PT_TLS`, other machines or classes
  (NOTSUP), and W+X, misaligned or page-sharing segments and images over
  256 MiB (INVAL). Pages get their segment's protection; the region is
  `VR_IMAGE` like a PE mapping.
* **Startup.** The child gets a 1 MiB committed stack and one thread at the
  entry point with System V entry state: RSP ≡ 8 (mod 16) over a null return
  address, `rdi` = the read-only `TweakStartup`. `argv`/`envp` point at
  NUL-terminated strings inside the same block. At most 256 arguments and
  256 environment strings, 60 KiB of strings in total; each block must end
  with its NUL.
* **Inherited handles.** `handles[i]` is duplicated into the child with
  `rights[i]` (0 = the same rights; wider is PERM); 0 leaves slot `i` empty
  (the child sees 0). By convention slots 0, 1 and 2 are stdin, stdout and
  stderr. Every handle is validated before the process is created.
* **Pipes.** 16 KiB ring, 1024 pipes. Calls never block; wait on the end
  (`WAIT_ONE`/`WAIT_MULTIPLE`) and retry. The read end is signaled while
  data is buffered or no writer is left; the write end while space is free or
  no reader is left. Closing the last handle to an end wakes the other one.
* **Keyboard.** One queue of 256 events shared by every input handle, fed by
  the PS/2 driver (IRQ1). When the queue is full the newest event is
  dropped.
* **Display.** One owner at a time. The first `DISPLAY_MAP` takes the
  framebuffer and stops the kernel console from drawing on it; the owner's
  death releases it (the console redraws). The mapping is never freed as
  memory and no `VM_*` call applies to it.

## M9 additive extension (still ABI 2)

`TWEAK_SYS_ABI` still returns `2`. M9 appends calls 87–91; 0–86 keep their
numbers and contracts, except that `FS_OPEN` now accepts flags (0 still means
read-only, exactly as before). `ABI_INFO(1)` returns 92 and `ABI_INFO(2)`
adds `FS_WRITE (1<<26)`. `VOLUME_INFO` reports TweakFS volumes with
`fs_type` `0x7F5` and `TWEAK_VOLUME_READONLY` only when they can't be
written. The format is specified in [TWEAKFS.md](TWEAKFS.md).

### New errors

| Value | Name | Meaning |
|---|---|---|
| -12 | `TWEAK_ERR_EXIST` | The name already exists (exclusive create, mkdir, rename over a directory) |
| -13 | `TWEAK_ERR_NOSPC` | The volume has no free block or inode |
| -14 | `TWEAK_ERR_NOTEMPTY` | The directory to remove still has entries |

### Calls

| Number | Name | Arguments | Result |
|---|---|---|---|
| 72 | `FS_OPEN` (extended) | volume, path, length, flags: 1 WRITE, 2 CREATE, 4 TRUNCATE, 8 EXCLUSIVE | file handle (READ, QUERY, plus WRITE with WRITE) |
| 87 | `FS_MKDIR` | volume, path, length | 0; EXIST if the name is taken |
| 88 | `FS_REMOVE` | volume, path, length | 0; NOTEMPTY for a non-empty directory; STATE while the file is open |
| 89 | `FS_RENAME` | volume, from, from length, to, to length | 0; a file may replace a file (STATE if that file is open) |
| 90 | `FILE_SET_SIZE` | file (WRITE), size (≤ 1 TiB) | 0; shrinking frees blocks, growing reads as zeros |
| 91 | `FS_STAT` | volume, path, length (0 = root), buffer, size (≥ 32) | 0; writes `TweakStat` (works on FAT too) |

```c
typedef struct { u32 size, type; u64 bytes, mtime, id; } TweakStat;  /* 32 bytes; type 1 file, 2 dir */
```

### Contracts

* CREATE and TRUNCATE require WRITE; EXCLUSIVE requires CREATE. WRITE on a
  read-only volume (any FAT volume) is PERM, as are `FS_MKDIR`, `FS_REMOVE`
  and `FS_RENAME` there.
* `FILE_WRITE` on a TweakFS file copies the whole span in first (1 MiB per
  call), then commits it as one transaction: either all of it is durable or
  none of it is. A bad buffer changes nothing.
* `FILE_READ`/`FILE_QUERY` always see the current size, including writes
  made through other handles.
* A file can't be removed or replaced while any process has it open.
  Directories can't be moved into themselves.
* `mtime` comes from the CMOS clock read at boot plus elapsed ticks (0 when
  no clock was readable).

## M10 additive extension (still ABI 2)

`TWEAK_SYS_ABI` still returns `2`. M10 appends calls 92–95 for TweakFS
snapshots; 0–91 are unchanged. `ABI_INFO(1)` returns 96 and `ABI_INFO(2)`
adds `FS_SNAPSHOT (1<<27)`. The on-disk side is in
[TWEAKFS.md](TWEAKFS.md#snapshots-v2).

### Calls

| Number | Name | Arguments | Result |
|---|---|---|---|
| 92 | `FS_SNAPSHOT_CREATE` | volume, name, length (1..63) | snapshot id (> 0); EXIST for a taken name, NOSPC at 64 snapshots |
| 93 | `FS_SNAPSHOT_LIST` | volume, index, buffer, size (≥ 104) | 1 and a `TweakSnapshot`, 0 past the end (FAT volumes have none) |
| 94 | `FS_SNAPSHOT_DELETE` | volume, id | 0; STATE while a rollback to it is scheduled |
| 95 | `FS_SNAPSHOT_ROLLBACK` | volume, id, flags: 1 AT_BOOT | 0; now: STATE while any file on the volume is open; AT_BOOT: at the next mount, id 0 cancels |

```c
typedef struct {
    u32 size, flags;                /* flags: 1 = rollback scheduled for the next boot */
    u64 id, generation, time, blocks;
    char name[64];                  /* NUL-terminated */
} TweakSnapshot;                    /* 104 bytes */
```

### Contracts

* Create, delete and rollback need a writable TweakFS volume (PERM
  otherwise) and are each one atomic, durable transaction.
* Names follow the file-name rules (INVAL otherwise) and are unique
  ignoring ASCII case. Ids are never reused on a volume.
* After an immediate rollback the volume's files are those of the snapshot;
  the snapshot itself remains. The kernel logs
  `tfs: volume N rolled back to snapshot ID`.
* A scheduled rollback happens while the kernel mounts the volume, before
  init starts, and is logged as `vol: N scheduled rollback to snapshot ID:
  done`.

## M11 additive extension (still ABI 2)

`TWEAK_SYS_ABI` still returns `2`. M11 adds boot trials: call 96 is
appended, and `FS_SNAPSHOT_ROLLBACK` gains a flag. `ABI_INFO(1)` returns 97
and `ABI_INFO(2)` adds `BOOT_TRIAL (1<<28)`.

| Number | Name | Arguments | Result |
|---|---|---|---|
| 95 | `FS_SNAPSHOT_ROLLBACK` (extended) | volume, id, flags: 2 TRIAL, boots (1..8) | 0; TRIAL: unless a boot is confirmed within `boots` boots, the boot after them rolls back to `id`; id 0 ends a trial. AT_BOOT together with TRIAL is INVAL |
| 96 | `FS_BOOT_CONFIRM` | volume | 1 when a trial was running (it ends, the changes stay), 0 otherwise (also on FAT) |

`TweakSnapshot.flags` gains `TWEAK_SNAPSHOT_TRIAL (2)` for the trial's
fallback, with the boots it still allows in bits 8–15. The fallback cannot
be deleted (STATE) while the trial runs.

The kernel logs `vol: N trial boot, fallback snapshot ID, K more boots
before it falls back` for each counted boot, `vol: N unconfirmed trial,
rollback to snapshot ID: done` when it falls back, and `tfs: volume N boot
confirmed, trial ended`. In TweakOS Native the session shell confirms the
boot once it is running with a keyboard.

## M12 additive extension (still ABI 2)

No new calls. `INPUT_OPEN` accepts device `1` (`TWEAK_INPUT_POINTER`): every
mouse feeds one pointer queue, as every keyboard (PS/2 or USB) feeds the
keyboard queue (device `0`). `INPUT_READ` on a pointer handle returns
16-byte events. `ABI_INFO(2)` adds `POINTER (1<<29)`.

```c
typedef struct {
    i32 dx, dy;      /* relative motion in device counts, x right, y down */
    i16 wheel;       /* steps, positive away from the user */
    u8 buttons;      /* held after this event: 1 left, 2 right, 4 middle */
    u8 reserved;
    u32 time;        /* tick of the newest motion in it */
} TweakPointerEvent; /* 16 bytes */
```

Motion with unchanged buttons is merged into the newest unread event, so a
slow reader gets the total movement and never loses a button change to
motion. When the queue is full (256 events), new events are dropped, never
the oldest. Other device numbers are NOENT.


## M15 additive extension (still ABI 2)

Call 97 is appended. `ABI_INFO(1)` returns 98 and `ABI_INFO(2)` adds
`WALL_CLOCK (1<<30)`.

| Number | Name | Arguments | Result |
|---|---|---|---|
| 97 | `CLOCK_WALL` | — | wall-clock nanoseconds since 1970-01-01 UTC; STATE when no clock was readable at boot |

The value is the RTC reading taken at boot plus elapsed ticks, so it has
tick resolution (10 ms). It moves forward with the tick and is never set
from user mode. `TICKS` remains the monotonic clock;
`CLOCK_NS` (113, 0.22.1) is the same clock in nanoseconds, from the
processor's time-stamp counter calibrated against the PIT.

## 0.16.5 additive extension (still ABI 2)

Call 98 is appended. `ABI_INFO(1)` returns 99 and `ABI_INFO(2)` adds
`INPUT_INFO (1<<31)`.

| Number | Name | Arguments | Result |
|---|---|---|---|
| 98 | `INPUT_INFO` | `TweakInputInfo*`, size (≥ 32) | 0; INVAL when the size is short |

```c
typedef struct {
    u32 size, version;   /* 32, 1 */
    u32 ps2_present;     /* an i8042 controller answered */
    u32 ps2_irqs;        /* keyboard interrupts (IRQ 1) taken */
    u32 ps2_bytes;       /* bytes read from the keyboard port */
    u32 usb_keyboards, usb_mice;
    u32 keys;            /* key events queued for programs */
} TweakInputInfo;
```

It exists to diagnose a keyboard that does nothing on a real machine.
`tsh` shows it on its bottom line until the first key arrives. The PS/2
keyboard port is now also polled on every timer tick, for machines whose
keyboard interrupt never reaches the legacy PIC.

## 0.16.6 loader extension (still ABI 2)

No new calls. The native executable loader accepts two more things a static
PIE built with C++ contains:

- **`PT_TLS`**, when its image lies inside a loaded segment, `filesz ≤
  memsz ≤ 64 MiB`, and its alignment is a power of two no larger than a
  page. The kernel only validates it. The program's C library builds each
  thread's TLS block from it (tlibc: x86-64 variant II, FS pointing at the
  thread control block).
- **A PLT relocation table whose entries are all `R_X86_64_NONE`.** The
  linker leaves one behind when it relaxes a call it had already given a PLT
  slot, such as `__tls_get_addr` in the compiler's prebuilt C++ runtime.
  `DT_PLTREL` must be `DT_RELA`. A PLT entry of any other type still fails
  with "dynamic linking", because it needs a dynamic linker.

## 0.16.7: directory cookies (still ABI 2)

`FS_READDIR` can resume by cookie instead of by index. With
`TWEAK_READDIR_COOKIE` (bit 32) set in the index argument, the low 32 bits
are a cookie, 0 for the start, and the call returns the first entry after
the one that cookie came from.

`TweakDirEntry` grows to version 2, 280 bytes, adding `u64 cookie`. A
caller whose buffer is at least 280 bytes gets version 2 (`size` = 280);
a 272-byte buffer still gets version 1, and nothing past it is written.

An index counts the live entries, so removing an entry shifts every later
one down and an index-based listing then skips an entry. A TweakFS cookie
is a slot position, and slots never move: removing an entry leaves its
slot empty, and adding one fills an empty slot, splits a live entry's
spare space or appends a block. So a listing that resumes by cookie
returns every entry that stays in the directory exactly once, while
entries are removed as it goes. That is what POSIX requires of `readdir`,
and what `rm -r` and C++'s `std::filesystem::remove_all` rely on. Entries
added during a listing may or may not be returned, as POSIX allows.

In index mode the cookie field is 0 on TweakFS. On FAT, which is
read-only here, the cookie is the index plus one. An older kernel rejects
an index above 32 bits with `INVAL`, so a caller can fall back to
indexes.

## 0.17.0: the kernel log (still ABI 2)

| Number | Name | Arguments | Result |
|---|---|---|---|
| 99 | `KLOG_READ` | buffer, capacity (≥ 1) | bytes copied |

The kernel keeps the last 64 KiB of what it writes to the console in a
ring. That includes its own lines and the programs' `DEBUG` output, with
carriage returns left out. `KLOG_READ` copies the newest `min(capacity,
64 KiB)` bytes into the buffer, oldest first. When the ring has wrapped,
the copy can start in the middle of a line. A capacity of 0 is `INVAL`; an
unwritable buffer is `FAULT`. An older kernel answers `NOSYS`.

This is how the shell's `log` command shows the boot messages on a
machine with no serial port, for example the GPU survey (`log gpu`).

## 0.18.0: PCI devices for driver programs (still ABI 2)

| Number | Name | Arguments | Result |
|---|---|---|---|
| 100 | `PCI_INFO` | index, `TweakPciDevice*`, size (≥ 128) | 0; `NOENT` past the last device |
| 101 | `PCI_CLAIM` | index | 0 |
| 102 | `PCI_COMMAND` | index, bits (`MEMORY` 0x2, `MASTER` 0x4) | the command register |
| 103 | `PCI_MAP_BAR` | index, BAR (0..5), offset, size | the user address of an uncached mapping |

GPU drivers run as programs, not in the kernel, so a driver bug can't take
the kernel down. At boot the kernel records the display controllers
(`tweak/pcidev.h`, at most 4). A controller whose memory holds the
firmware's framebuffer, the one showing the screen, is listed but never
claimable. The others are claimable. Their memory BARs are sized at boot,
with decoding off for the moment it takes.

- **Claiming.** `PCI_CLAIM` makes the calling process the device's only
  owner. Claiming again is a no-op. A device someone else owns is
  `STATE`; the screen's device is `PERM`.
- **Owner-only calls.** `PCI_COMMAND` and `PCI_MAP_BAR` need ownership
  (`PERM` otherwise).
- **`PCI_COMMAND`** sets only memory decoding and bus mastering. Other
  bits are `INVAL`.
- **`PCI_MAP_BAR`** maps a page-aligned window inside one memory BAR as
  read-write, no-execute and uncached (PCD and PWT set), so register
  accesses reach the device in order. The mapping is a device region:
  it is never freed to the PMM.
- **When the owner exits** (or is killed), the kernel writes back the
  command register the firmware left. A crashed driver therefore never
  leaves a GPU decoding or mastering the bus.

`TweakPciDevice` (128 bytes, version 1) has the address, ids, class,
subsystem, the current command register, and each memory BAR's base and
size. `flags` reports `CLAIMABLE` 1, `CLAIMED` 2 and `MINE` 4.

The `gpu` program uses these calls: `gpu`, `gpu peek DEV BAR OFFSET` and
`gpu nvidia` (see REAL-HARDWARE.md).

## 0.20.0: configuration space (still ABI 2)

| Number | Name | Arguments | Result |
|---|---|---|---|
| 106 | `PCI_CONFIG_READ` | index, offset | the dword at `offset` |

The owner of a device reads its configuration space, one dword at a time:
`offset` is dword-aligned and below 256 (the standard header and the
capability list). Other offsets are `INVAL`; a device the caller does
not own is `PERM`, and an index past the last device is `NOENT`. Drivers need
it to walk capability lists, for example to find a modern VirtIO device's
registers (`net`'s virtio-net driver). Writing configuration space stays
the kernel's job (`PCI_COMMAND`).

## 0.20.0: the hardware clock in local time (still ABI 2)

| Number | Name | Arguments | Result |
|---|---|---|---|
| 107 | `CLOCK_ADJUST` | signed seconds | the wall clock afterwards, seconds since 1970 UTC |
| 108 | `KERNEL_UPDATE` | buffer, length | 0.20.2: 0; an x86-64 ELF kernel goes into the spare slot of the BIOS boot partition (two slots after stage 2), and stage 2 is pointed at it only after it is on the disk; the running kernel is untouched until `REBOOT`. `NOENT`: no BIOS boot partition with TweakOS's loader (UEFI machines); `INVAL`: not an x86-64 ELF executable, or too big for a slot |
| 109 | `REBOOT` | — | 0.20.2: flushes every disk and restarts the machine (PC reset control, then the keyboard controller); does not return |

The kernel reads the PC's hardware clock at boot as UTC. Windows keeps it
in local time instead, so on a laptop that also runs Windows TweakOS's
clock is off by the time zone. `init` reads `/TweakOS/Config/clock`
(`rtc=local` and `zone=...`, written by TweakShell's `clock` command) and
moves the wall clock to UTC with this call. The kernel never writes the
hardware clock, so Windows' time is left alone. `delta` is at most a day
either way (INVAL otherwise); STATE when there is no clock or the result
would be before 1970.

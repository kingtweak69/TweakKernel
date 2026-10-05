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

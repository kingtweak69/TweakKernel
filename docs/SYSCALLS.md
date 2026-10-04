# Tweak syscall ABI (M1)

This is the Tweak-native entry from ring 3. It is not a Linux syscall table
and not POSIX.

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
| -1 | `TWEAK_ERR_NOSYS` | Number is not in the M1 table |
| -2 | `TWEAK_ERR_FAULT` | User pointer is not a canonical mapped user span |
| -3 | `TWEAK_ERR_INVAL` | Length or argument rejected |
| -4 | `TWEAK_ERR_NOMEM` | No physical page or map window left |
| -5 | `TWEAK_ERR_BADH` | Handle is 0, negative, stale, wrong type, or empty |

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
| 3 | `TWEAK_SYS_MAP` | `rdi` length, at most 1 MiB | map handle |
| 4 | `TWEAK_SYS_HANDLE` | `rdi` handle | user virtual base of that mapping |
| 5 | `TWEAK_SYS_TICKS` | none | PIT tick counter |

There is no sleep call. A process that only needs to be preempted runs. The
acceptance worker polls `TWEAK_SYS_TICKS` between user-mode spins so the PIT
can interrupt it. That poll is not the switch.

Map handles point at pages in `0xA00000`–`0xC00000`. Those pages are user
writable and NX. A map is installed only after every page is allocated. If a
page or the handle slot fails, the kernel unmaps and frees the pages from
that attempt and does not move the cursor. The handle id is
`(generation << 8) | slot` with slot in 1..16. Generation starts at 1 and
increases on close, so a stale id fails. The id is not a kernel pointer.
`TWEAK_SYS_DEBUG` checks every page of the user span: canonical, no wrap, and
present user entries at each page-table level.

Numbers are stable for M1 only. M1 is not frozen.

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
| -2 | `TWEAK_ERR_FAULT` | User pointer is not a mapped user span |
| -3 | `TWEAK_ERR_INVAL` | Length or argument rejected |
| -4 | `TWEAK_ERR_NOMEM` | No physical page or map window left |
| -5 | `TWEAK_ERR_BADH` | Handle is 0, out of range, or empty |

Returning to the same process uses `SYSRET` (`rcx` = user RIP, `r11` = user
RFLAGS, CS/SS from `STAR`). If the call switches processes, the resume path
is `IRETQ` from the same saved frame. `SFMASK` clears TF, IF, DF, NT, and AC
for the kernel window. User RFLAGS, including IF, are restored.

`STAR[47:32]` is kernel CS `0x08`, so `SYSCALL` loads SS `0x10`.
`STAR[63:48]` is `0x28`, so `SYSRET` loads SS `0x33` and CS `0x3B`.

## Calls

| Number | Name | Arguments | Result |
|---|---|---|---|
| 0 | `TWEAK_SYS_DEBUG` | `rdi` user buffer, `rsi` length (1..256) | bytes written |
| 1 | `TWEAK_SYS_YIELD` | none | 0 when resumed |
| 2 | `TWEAK_SYS_EXIT` | `rdi` status | does not return |
| 3 | `TWEAK_SYS_MAP` | `rdi` length, at most 1 MiB | 1-based map handle |
| 4 | `TWEAK_SYS_HANDLE` | `rdi` handle | user virtual base of that mapping |
| 5 | `TWEAK_SYS_TICKS` | none | PIT tick counter |

There is no sleep call. A process that only needs to be preempted runs. The
acceptance worker polls `TWEAK_SYS_TICKS` between user-mode spins so the PIT
can interrupt it. That poll is not the switch.

Map handles point at pages in `0xA00000`–`0xC00000`, user-writable and NX.
The kernel object stays in the process handle table.

Numbers are stable for M1 only.

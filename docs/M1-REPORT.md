# M1 report

Branch `develop/m1`, based on tag `v0.1.0-m0` (`83e42f2`). The tag was not moved.
`main` was not moved. M1 is not frozen.

`make test`: 117 passed, 0 failed. The original M0 checks are included.

`make qemu` on this tree printed `M1 acceptance passed`. The COM1 capture
showed, without `PANIC:`, `fault: leaked`, or `ud: leaked`:

- M0 bring-up through `M0_OK TweakKernel 0.2.0-m1`
- four processes and four CR3 values (`tweak-init`, `m1-worker`, `m1-fault`, `m1-ud`)
- `user: ring3` with `cs=3b` for pids 1 through 4 (hardware CS on the timer frame)
- `sched: preempt` between those pids while RIP was still the user entry
- `syscall:` from the live processes, including map handle `257` (`(1 << 8) | 1`)
- `init: mapped` after a handle was turned into a user pointer and written
- `proc: fault pid=3 vec=14 cr2=0x1000` and the kernel kept scheduling
- `proc: fault pid=4 vec=6` from `ud2` after `ud: enter`
- `proc: exit pid=2 status=0` and `proc: exit pid=1 status=0` after init's map,
  rejected handle (`id=4 -> -5`), and unknown syscall (`id=99 -> -1`)
- `M1_OK TweakKernel 0.2.0-m1` only once every test process is dead or faulted
  and those checks have already been logged. The kernel then halts.

## Hardening in this tree

Same-process `SYSRET` is used only when the resume RIP is canonical user, CS is
`0x3B`, and RFLAGS is benign. Anything else returns with `IRETQ` still in the
kernel. User pointers must be a canonical span, and every page must be present
and user at each page-table level. User write+execute is rejected. Writable
kernel-half leaves are NX after `EFER.NXE`, before the first user process.
User ELF images must be `ET_EXEC`. `ET_DYN`, dynamic headers, overlap,
write+execute, kernel addresses, and a non-executable entry are rejected.
User `#PF`, `#GP`, and `#UD` are contained. A failed `TWEAK_SYS_MAP` unmaps
and frees the pages it allocated and does not install a handle or move the
cursor. Handles carry a generation and a type. The scheduler will not run a
table with two `RUNNING` slots.

## Real, temporary, not done

Real: ring 3, guarded `SYSCALL`/`SYSRET`, per-process page tables, static user
ELF load, timer preemption, fault containment for `#PF`/`#GP`/`#UD`,
generational map handles, the six calls above.

Temporary: the low 4 GiB identity map still exists in the kernel CR3 and is
still executable. Dead user address spaces are not reaped. PIT plus PIC, one
CPU. `IRETQ` resumes a switched or unsafe frame even though the fast path is
`SYSRET`. The PE reloc directory is still the one-byte M0 anchor.

Not in M1: filesystem, drivers, network, POSIX, Linux ABI, SMP, APIC, a
general capability model. Do not start M2 from this note. M1 is not frozen.

# M1 report

Branch `develop/m1`, based on tag `v0.1.0-m0` (`83e42f2`). The tag was not moved.

`make test`: 43 passed, 0 failed. The original 24 M0 checks are included.

`make qemu` on this tree printed `M1 acceptance passed`. The COM1 capture
showed, without `PANIC:`:

- M0 bring-up through `M0_OK TweakKernel 0.2.0-m1`
- three processes, three CR3 values (`tweak-init`, `m1-worker`, `m1-fault`)
- `user: ring3` with `cs=3b` for pids 1, 2, and 3 (hardware CS on the timer frame)
- `sched: preempt` between those pids while RIP was still the user entry, before their first syscall
- `syscall:` from pid 1, pid 2, and pid 3 (`DEBUG`, `MAP`, `HANDLE`, `TICKS`, `EXIT`)
- `init: mapped` after a handle was turned into a user pointer and written
- `proc: fault pid=3 vec=14 cr2=0x1000` and the kernel kept scheduling
- `proc: exit pid=2 status=0`
- `syscall: pid=1 id=4 -> -5` and `id=99 -> -1` (bad handle, unknown number)
- `M1_OK TweakKernel 0.2.0-m1`

## Real, temporary, not done

Real: ring 3, `SYSCALL`/`SYSRET`, per-process page tables, user ELF load,
timer preemption, fault containment, process-local handles, the six calls above.

Temporary: low 4 GiB identity map still exists in the kernel CR3 only.
Kernel data is still executable. Dead user pages and page-table pages are not
freed. PIT plus PIC, one CPU. `IRETQ` resumes a switched process even though
the fast path is `SYSRET`. The PE reloc directory is still the one-byte M0 anchor.

Not in M1: filesystem, drivers, network, POSIX, Linux ABI, SMP, APIC, a
general capability model.

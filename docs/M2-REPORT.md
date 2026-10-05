# M2 report

Branch `develop/m2`, started from tag `v0.2.0-m1` (`9dac452`). That tag was
not moved. M0 tag `v0.1.0-m0` was not moved. M2 is not tagged.

Version string: `0.3.0-m2`.

## What was added

Spawn of the embedded `m2-child` image, wait/exit, zombie reaping, user
page-table reclaim, deferred kernel-stack free, anonymous map/unmap, a
fixed port queue, handle rights, `BLOCKED`/`ZOMBIE` scheduler states, and
`TWEAK_SYS_SLEEP`. Syscall numbers 0 through 5 are unchanged. ABI version is 2.
No filesystem, storage, network, USB, audio, GPU, GUI, POSIX, or SMP.

## Proof

`make test`: 147 passed, 0 failed.

`make qemu`: `M2 acceptance passed (QEMU status 124)`. The serial log contains
`M0_OK TweakKernel 0.3.0-m2`, then the M1 ring-3, preempt, `#PF`, and `#UD`
lines, then `M1_OK`, the spawn/wait/IPC markers, and:

```text
proc: exit pid=5 status=0 name=m2-parent
orphan: detached pid=10 slot=0
orphan: child
proc: exit pid=10 status=0 name=m2-hold
reap: pid=10 held=23 freed=23
orphan: exited pid=10 slot=0
orphan: reused slot=0 pid=11
reap: pid=11 held=23 freed=23
orphan: reaped pid=11 slot=0
M2_OK TweakKernel 0.3.0-m2
```

`M2_OK` is after `M1_OK`. There is no `PANIC:` and no `reap: leak`. Each of
the four waited children held 23 pages and the destroy walk freed 23.
`m2-parent` then spawned `m2-hold` and exited without waiting. The child was
still alive (`orphan: detached`), ran (`orphan: child`), and exited. Its
slot was allocated again (`orphan: reused slot=0`) and that process was
reaped with the same 23 pages. A parent pid check rejects a reused slot, so
the new process is not the child's parent.

## Not done

No tag. No filesystem or drivers. Page-table pages created by `SYS_ANON` are
freed when the process dies, not at unmap time. The kernel identity map is
still executable. One CPU.

# Kernel requirements for the Linux compatibility runtime (design, post-M6)

Status: design. The Linux compatibility runtime itself is a planned TweakOS
component (the Linux counterpart of TweakWin) and is not designed yet. This
document only fixes what **TweakKernel** must provide so that the runtime is
possible and fast, and so that nothing built from M7 on rules it out.

TweakOS is not Linux. The runtime lets unmodified Linux x86-64 programs run
on TweakKernel; its first job is the gaming stack: Mesa, Wine/Proton, DXVK
and VKD3D-Proton, and the games themselves.

## Hard rule: never break dual-boot gaming

Until the runtime runs the user's games at least as well as the Debian
install does, the Debian install stays bootable and untouched. TweakKernel
boots from its own image beside it. Nothing in the TweakOS boot path may
write to the Linux root, its EFI entries, or its partitions. A change that
risks this needs explicit sign-off.

## Decision: a native personality, not translation from outside

Linux programs execute the `syscall` instruction directly into TweakKernel.
Each process carries a **personality** (TweakOS native, or Linux) chosen when
it is spawned. The syscall entry (`kernel/arch/x86_64/syscall.S`, **exists**)
dispatches on it: native numbers go to the existing table, Linux numbers to a
Linux table. No ptrace-style trapping, no user-space syscall server on the
hot path. This is the WSL1 / FreeBSD Linuxulator model, done in the kernel
because games issue a great many syscalls.

Linux calling convention on that path: number in `rax`, arguments in `rdi`,
`rsi`, `rdx`, `r10`, `r8`, `r9`, result in `rax`, errors as `-errno`. The
Linux table may be partly implemented by the runtime in user space for cold
calls; hot calls (futex, mmap, read/write, ioctl on GPU nodes, epoll) are in
the kernel.

## What the kernel must provide

### Processes and loading

- ELF loading of `ET_DYN` executables and a `PT_INTERP` interpreter (the
  distribution's own `ld-linux-x86-64.so.2`), with the Linux initial stack:
  argv, envp, auxv (`AT_PHDR`, `AT_ENTRY`, `AT_BASE`, `AT_RANDOM`,
  `AT_SYSINFO_EHDR`, `AT_HWCAP`, …). Today `userelf.c` rejects
  `PT_INTERP`/`PT_DYNAMIC` and loads static `ET_EXEC` only.
- A vDSO page (`clock_gettime`, `gettimeofday`, `getcpu`) so timing does not
  cost a syscall.
- `clone` with the thread flags Linux threads use (`CLONE_VM`,
  `CLONE_SETTLS`, `CLONE_CHILD_CLEARTID`, …) on top of the existing thread
  objects (**exist**), and `fork`/`vfork` semantics (copy-on-write address
  spaces; the VM layer needs CoW).
- `execve`, process groups, sessions, controlling terminals (the terminal
  channels from M6 are the base), `wait4`/`waitid`, exit codes.
- `arch_prctl(ARCH_SET_FS)`: TLS base per thread (the native `TLS_SET` exists;
  it must set `FS` the way Linux libc expects).

### File descriptors

- A per-process Linux fd table whose entries are TweakKernel handles (the
  handle table is **already growable** to 4096 entries since M5; Linux
  programs routinely want more, so the ceiling rises).
- `dup`/`dup2`/`dup3`, `O_CLOEXEC`, `fcntl`, `close_range`.
- Pipes, `eventfd`, `timerfd`, `signalfd`, `memfd_create`, `epoll`, `poll`,
  `select`.
- **Unix domain sockets with `SCM_RIGHTS`** (passing fds). Wayland, X11, D-Bus
  and Vulkan's window-system integration all depend on it. This needs handle
  passing over ports (also required by `DRIVERS.md`).

### Memory

- Full `mmap`: anonymous and file-backed, private and shared, `MAP_FIXED`,
  `MAP_FIXED_NOREPLACE`, `MAP_NORESERVE`, `MAP_POPULATE`; `mprotect`,
  `munmap` of partial ranges, `mremap`, `madvise`, `msync`.
- Wine and Proton are the stress case: they reserve and carve up huge ranges
  of the low 4 GiB at fixed addresses, change protections constantly, and
  rely on guard pages and exact fault semantics.
- Huge pages for large GPU-adjacent buffers.

### Threads, waiting, signals

- `futex` (wait, wake, requeue, bitset, PI) and **`futex_waitv`**, which
  Proton's fsync uses. These map onto the existing wait machinery but need
  address-keyed waiting.
- Signals with Linux semantics: per-thread masks, `rt_sigaction`,
  `sigaltstack`, `rt_sigreturn`, and the exact Linux signal frame
  (`ucontext`, `siginfo`) on the user stack. Synchronous faults (SIGSEGV,
  SIGBUS, SIGILL, SIGFPE) must be deliverable to the faulting thread with the
  faulting address. The existing exception path (`EXC_HANDLER`/`EXC_RETURN`,
  **exists**) is the native counterpart; the Linux frame is built by the
  kernel, not by a user-space shim, because Wine depends on fault speed.
- `sched_yield`, `sched_setaffinity` (meaningful once SMP exists),
  `getrusage`, timers (`clock_nanosleep`, `timer_create`).

### Filesystem view

- A VFS that can mount the Linux runtime's root (a distribution tree on a
  TweakOS volume) and synthetic trees:
  - `/proc` (self/maps, self/exe, self/fd, cpuinfo, meminfo, stat): Wine,
    Mesa and games read these.
  - `/sys` (`/sys/class/drm`, `/sys/bus/pci/devices`): Mesa finds GPUs here.
  - `/dev` (`null`, `zero`, `urandom`, `tty`, `pts/*`, `dri/card*`,
    `dri/renderD*`, `nvidia*`, `input/event*`, `shm`).
- `inotify` is wanted by many programs; `fanotify` is not.

### GPUs (the gaming path)

The expensive part of a gaming driver (shader compilers, Vulkan, DirectX
translation) is user space: Mesa, DXVK, VKD3D-Proton. Under the runtime these
run unmodified. TweakKernel's GPU drivers (`DRIVERS.md`) only implement the
kernel interfaces they call:

- **Radeon 780M**: the DRM core ioctls plus the **amdgpu** ioctls on
  `/dev/dri/renderD128` (buffer create, CPU map, VM map, command submission,
  context and syncobj management, `wait_fences`, info queries). The spec is
  the public `amdgpu_drm.h` and `drm.h`. Mesa's RADV runs on top. This is the
  first GPU gaming target.
- **RTX 5050**: either NVIDIA's resource-manager ioctls on
  `/dev/nvidiactl`, `/dev/nvidia0`, `/dev/nvidia-uvm` (the only road to
  NVIDIA's Vulkan driver and CUDA; NVIDIA's userspace requires the kernel side
  to report one exact driver version, so one version is pinned), or the
  nouveau interface for Mesa's NVK (no CUDA). Decided after the Radeon path
  works.
- GPU ioctls translate onto the driver's shared-memory submission rings and
  fence objects; no IPC round trip per submit.
- **Hybrid laptop note**: the panel is wired to the Radeon. Frames rendered on
  the RTX are copied to a Radeon-scanned buffer (PRIME). That needs buffer
  objects that both drivers can import.

### Display and input

- A Wayland server for runtime programs, with Xwayland for X11 programs.
  Whether TweakDesktop speaks Wayland directly or the runtime bridges it onto
  TweakDesktop's protocol is a runtime decision; the kernel requirement is
  only shared buffers, fences and fd passing.
- `evdev`-style input devices under `/dev/input` for games that read them
  directly, plus controller support (USB HID first).

### Audio

- Not a kernel concern beyond device access: the runtime presents a
  PipeWire/PulseAudio-compatible endpoint backed by TweakOS audio.

## Known limits (no design fixes these)

- Kernel-level anti-cheat does not run under the runtime, just as it does not
  run on Linux.
- Programs that load Linux kernel modules or depend on Linux-specific kernel
  internals (eBPF, io_uring corner cases, cgroups for sandboxes) get
  emulation or nothing, case by case.
- CUDA needs NVIDIA's closed userspace. It can only run under the runtime if
  the NVIDIA ioctl path is implemented; it is never part of TweakOS itself.

## Order

The runtime does not wait for GPUs. A useful order:

1. Personality dispatch, the Linux syscall table skeleton, dynamic ELF
   loading, auxv, TLS: a static then a dynamic "hello" from a real Debian
   userland.
2. fd table, pipes, epoll, futex, signals, full mmap: shells and coreutils.
3. Unix sockets with `SCM_RIGHTS`, `/proc`, `/sys`, `/dev`: graphical
   programs over the Wayland bridge with CPU rendering (llvmpipe).
4. The amdgpu interface on the Radeon driver: RADV, then DXVK/Proton.
5. NVIDIA, if and when.

Each step is gated by running real distribution binaries, the same way the
browser is gated by real conformance suites.

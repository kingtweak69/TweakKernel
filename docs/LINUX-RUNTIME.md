# Linux runtime on TweakKernel

Unmodified Linux x86_64 userland, on the kernel that is already booting
TweakOS Native. This is a personality, not a second kernel and not a change
to the native syscall table. Native programs keep ABI 2. A Linux program is
recognized when it is exec'd, and from then on the same `SYSCALL` instruction
is decoded with the Linux number table.

Milestone 1, in this tree, runs static musl binaries: a hello world, a small
program that maps memory and reads a file, and a static busybox (`echo`,
`cat`, `true`, `false`, `uname`). Dynamic linking, fork, threads, signals,
sockets, ptys, and DRM are designed below and not implemented.

## What was actually read

TweakKernel (this repository) was read and the claims below about it were
checked against the source. The sibling private repositories
(`TweakWin`, `TweakDesktop`, `TweakShell`, `TweakOS`, `TweakLang`,
`TweakWatcher`, `TweakBrowser`, `TweakVisor`) were not. The credential
available in this environment is scoped to TweakKernel; the GitHub API
returns 404 for each of those names, which for a private repository means
"not visible," not "does not exist."

So the audit of those components is in two layers:

- **Checked here.** The kernel they would be moving onto: one `SYSCALL`
  entry, one number table, a static ELF loader, a VM that can reserve and
  commit private pages and can protect image pages, no CoW, no file-backed
  mmap, no fork, no signals, no ptys, no sockets, no symlinks. Native disk
  executables (the Rust `init` / `tsh` / `hello`) are position-independent
  and are not classified as Linux.
- **Inferred, and marked as such.** What those programs needed when they
  ran on Linux, from the owner's description of the architecture
  (`TweakWin` `backend/kb_host.c` as the Linux-host backend with a Vulkan
  and X11 path, `tlibc` mirroring glibc layouts in `docs/TLIBC.md`,
  `TweakOS/docs/TWEAKCOMPAT.md` naming a future Linux ABI provider) plus
  the interfaces those kinds of programs actually use. This is not a
  syscall trace of those trees. Treat the priority order as a plan to
  confirm against the sources, not as a measurement.

A static musl hello and a minimal static busybox were built on this machine
and traced with `strace` on Linux before the kernel side was written. Those
traces are measurements. They are what milestone 1 implements.

## Audit, in the order that unlocks the system

The native desktop is already booting. The Linux runtime is for the
software that still speaks Linux, until each piece gets a native backend.
The order below is "what makes the old system usable again soonest," not
"what is easiest in isolation." Milestone 1 is the bottom of that stack
(a static binary that can print and read a file). The desktop does not
move until the later milestones.

### 1. TweakWin Linux-host backend, then Vulkan / X11

Inferred. `backend/kb_host.c` is the process that used to own the screen,
the keyboard, and the GPU while the rest of TweakOS ran on Linux. Until
the native TweakWin runtime lands, this is the largest single piece of
the old system.

What that path needs, in the order it fails without them:

| Need | Why it blocks | Where it shows up |
|---|---|---|
| Dynamic linker (`ld-linux` or `ld-musl`) and file-backed `mmap` | The real binary is not static. `PT_INTERP`, `open` of `libvulkan.so` / `libX11.so`, `mmap` of those files, `mprotect` of RELRO | Milestone 2 |
| `clone` + `futex` + `set_robust_list` (+ `rseq` for current glibc) | A window system is threaded. glibc aborts or spins if thread primitives return `ENOSYS` | Milestone 3 |
| `AF_UNIX` sockets, `socketpair`, `poll` / `ppoll` | X11 is a socket to `/tmp/.X11-unix/X0`. A lot of in-process IPC is a socketpair | Milestone 4 |
| `/dev/dri/card0` DRM/KMS ioctls and `mmap` of dumb or DMA-BUF objects | The Vulkan and KMS path. libdrm issues `DRM_IOCTL_VERSION`, `SET_MASTER` or leasing, `MODE_CREATE_DUMB`, `MODE_MAP_DUMB`, `MODE_ADDFB`, page flips, and events | Milestone 6 |
| evdev: `/dev/input/event*`, `EVIOCGBIT`, `read` of `input_event` | Keyboard and pointer if the backend does not use the native input calls | Milestone 6 |
| `memfd_create` or `/dev/shm`, `eventfd`, `timerfd`, `signalfd` | Buffer sharing and the event loop | Milestone 4–6 |
| `/proc/self/maps`, `/proc/self/exe`, `/sys/devices/...` | Loaders and the Vulkan ICD probe these | Milestone 2, thin versions |

A nested X server (TweakWin as an X client of nothing, or a tiny Xwayland-style
path later) is the faster way to pixels than a full DRM driver, and it is
mostly milestone 4. Direct Vulkan is milestone 6 and depends on the GPU
driver work already in progress. The runtime should grow the Unix-socket
path first so a Linux TweakWin can talk to whatever display backend exists,
and add DRM ioctls when the kernel's GPU driver has a device to expose.

### 2. TweakDesktop

Inferred. If TweakDesktop is the compositor and TweakWin is a client, it
needs the same DRM/evdev set as the row above, or it needs the native
display and input calls it can already make on this kernel
(`TWEAK_SYS_DISPLAY_*`, `TWEAK_SYS_INPUT_*`). If it is a client of TweakWin,
it needs the same IPC the Linux build used (a Unix socket or shared memory),
which is milestone 4. It does not need its own syscall set beyond that.

### 3. TweakShell

Inferred, and the reason milestone 5 exists. An interactive shell is
useless without `fork` / `execve`, `wait`, pipes, `dup`, a controlling
terminal (`posix_openpt`, `TIOCSCTTY`, termios), and `SIGCHLD` / `SIGINT` /
`SIGTSTP`. Static busybox `echo` and `cat` (milestone 1) prove the
process can run. They are not a shell. Busybox `ash` is the first real
shell to aim at, and it needs milestone 3 (fork) and milestone 5 (a pty)
before it is interactive. Scripts can come earlier, with pipes and
`fork` but no job control.

### 4. The rest of the old userland

Inferred. TweakBrowser is a large dynamic, threaded, GPU client (same
shape as TweakWin's Vulkan path, plus network sockets). TweakWatcher is
likely `inotify` / `fanotify` or a netlink-shaped event source; those are
late. TweakLang and the distro tools are ordinary dynamic ELF plus files
and processes: they fall out of milestones 2 and 3 once a real root
filesystem is mounted. None of them should be the first target.

### What milestone 1 measured

Built with `musl-gcc -static` and traced on Linux:

A hello world makes four syscalls after `execve`:

1. `arch_prctl(ARCH_SET_FS, …)`
2. `set_tid_address(…)`
3. `write(1, "LINUX_HELLO_OK\n", 15)`
4. `exit_group(0)`

Its TLS lives in the executable's own bss. It does not call `mmap`. The
startup code does require a real initial stack: `argc` at `(%rsp)`, then
`argv`, a null, `envp`, a null, then an auxiliary vector. It skips a
setuid-hardening path only when `AT_UID == AT_EUID`, `AT_GID == AT_EGID`,
and `AT_SECURE == 0`. `AT_PAGESZ` has to be 4096. `AT_PHDR` / `AT_PHNUM`
have to describe the real program headers or be zero (zero makes musl
skip the walk).

Busybox `echo` adds `brk`, a `MAP_FIXED|PROT_NONE` guard page over the
first break page, an anonymous `mmap`, and `munmap`. Busybox `cat` adds
`open` (`O_RDONLY|O_LARGEFILE`), `read`, `close`. Busybox `uname` adds
`uname` and `writev`, and tolerates `ioctl(TIOCGWINSZ)` returning
`ENOTTY`. Busybox `true` is the hello set without the write.

Those are the syscalls milestone 1 implements, plus the small surround
that the same libc uses if a slightly richer program is run
(`mprotect`, `fstat` / `newfstatat`, `lseek`, `fcntl`, `dup` / `dup2` /
`dup3`, `getcwd`, `clock_gettime`, `gettimeofday`, `get*id`, `getpid`,
`gettid`, `prctl` name, `prlimit64`, `getrandom`, `rt_sigaction` /
`rt_sigprocmask` as successful no-ops, `madvise` ignored,
`set_robust_list` accepted and ignored). Anything else returns
`-ENOSYS` and is logged once (`linux: nosys <number>`).

The binaries themselves carry no `EI_OSABI` of Linux and no
`NT_GNU_ABI_TAG`. `musl-gcc -static` on this toolchain emits a System V
`ET_EXEC` with a `PT_GNU_STACK` and a `PT_GNU_RELRO`, and nothing else
the kernel can see. That is why classification cannot be "the note"
alone. See below.

## Design

### In the kernel, not in a user-mode layer

The translation lives in the kernel, selected per process. Three options
were real:

1. **In-kernel personality.** `syscall_dispatch` checks the current
   process and calls `linux_syscall` before any native number is
   interpreted. Linux `open` is syscall 2, which is native `EXIT`. The
   branch has to be first.
2. **A user-mode emulator** (a native process that loads the ELF and
   handles `SYSCALL` by some trap). On x86_64, `SYSCALL` does not trap
   to the current process. Intercepting it means binary rewriting, or a
   kernel entry that bounces every call back to user mode. That is a
   second personality plus an extra ring crossing, and it is strictly
   slower.
3. **A virtual machine** (the WSL2 shape). Wrong tool while the goal is
   "as fast as possible" and the guest ISA is the host ISA. It also
   duplicates the GPU and input work already happening in this kernel.

The register ABI already matches. Native and Linux both use `SYSCALL`
with the number in `rax` and arguments in `rdi`, `rsi`, `rdx`, `r10`,
`r8`, `r9`, and both clobber `rcx` and `r11`. The entry assembly does
not change. Only the number, the error codes, and the initial stack
differ. An in-kernel translator is the shortest path to a running
binary and the fastest steady state (one `SYSCALL`, no extra copy).

This is the same shape as the FreeBSD linuxulator and as WSL1, and it
matches the note already in the native syscall document: POSIX, if it
exists, is a personality on top of the native substrate. Linux is that
personality. It is not a second ABI version. `TWEAK_SYS_ABI` still
returns 2 for native processes.

### How a process becomes Linux

`proc_create_elf` parses the file. The image is Linux if any of these
hold:

1. `EI_OSABI` is `ELFOSABI_LINUX` (3).
2. A `PT_NOTE` in the first 64 KiB of the file is `NT_GNU_ABI_TAG` for
   GNU with OS = Linux.
3. `PT_INTERP` is present. The image is then rejected with the existing
   "needs an interpreter" error. Milestone 1 does not load `ld-linux`.
   The flag is recorded so the rejection is the Linux one, not a
   mis-detected native binary.
4. Otherwise, the file is `ET_EXEC` and has no `PT_DYNAMIC`. That is
   what `musl-gcc -static` and this busybox actually are. Native disk
   executables are `ET_DYN` with a dynamic section of relative
   relocations only, and the classifier test locks that: `build/native/hello`
   is not Linux. Embedded acceptance images are `ET_EXEC` too, but they
   are loaded by `userelf`, not by `proc_create_elf`.

A Linux image drops the two legacy fixed VM windows (the old image and
`MAP` holes at `0x400000` and `0xA00000`) so the link address `0x400000`
and the `brk` just past the image are free. A native image does not.
The initial stack is the Linux layout, `rsp` 16-byte aligned at `argc`,
with the auxiliary vector described above. File descriptors 0, 1, and 2
are the kernel console. The program break starts at the first page after
the image and is not mapped until `brk` raises it.

`static-pie` Linux binaries (`ET_DYN`, no ABI note, no interpreter) are
classified as native today and will not run. Milestone 1 does not need
them. When dynamic linking lands, the interpreter and the ABI note are
the signal; a note-less static PIE should be opted in the same way
`ET_EXEC` is now, or the toolchain should be passed `-Wl,-z,note` style
markers. That choice is listed under decisions.

### What the native side deliberately does not do

- Native syscall numbers, the ABI 2 return value, and the acceptance
  markers are unchanged.
- `W^X` still applies. A Linux `mmap` or `mprotect` with write and
  execute is `EINVAL`. JIT and a writable GOT that is also executable
  are out of scope.
- Linux errors are Linux errnos (`-ENOENT` is -2, which is not
  `TWEAK_ERR_FAULT`). The personality returns them only to Linux
  processes.
- The main thread's Linux tid is the process id, which is what Linux
  does for the first thread. The kernel's internal tid (the high half
  of the id space, kept for the Windows-shaped native API) is not
  visible to Linux code. `getpid` and `gettid` match.
- There is one thread. `clone` is `ENOSYS`.
- Paths are volume paths. A leading `/` is ignored, then each mounted
  volume is tried, TweakFS first. `/dev/null`, `/dev/zero`, `/dev/console`,
  and `/dev/tty` are synthetic. `/proc`, `/sys`, and `/etc` return
  `ENOENT` without touching a volume. Writes and `O_CREAT` return
  `EROFS`. That keeps the Linux demos from modifying the disk the
  acceptance boots are hashing.
- Reads on the console return 0 (EOF) instead of blocking. There is no
  tty line discipline yet. `TIOCGWINSZ` on the console reports 80×25.
- Signals are not delivered. `rt_sigaction` and `rt_sigprocmask` return
  success so libc can install handlers; nothing is ever raised.
- `uname` reports `Linux`, `tweak`, `6.1.0-tweak`, `x86_64`. The release
  string is a choice; see decisions.

### Milestone plan

Each milestone is "the previous one still runs, and this new class of
program starts." None of them replace the native ABI.

| Milestone | User-visible result | Kernel work |
|---|---|---|
| **1 (this change)** | Static musl hello, a static musl program using `mmap` / `uname` / `open`, static busybox `echo`, `cat`, `true`, `false`, `uname` | Personality bit, Linux initial stack, the syscalls listed above, anonymous `mmap` including `MAP_FIXED` and `PROT_NONE`, `brk`, read-only open of volume files, console stdio |
| **2** | A dynamically linked musl (then glibc) hello, `ld-linux` / `ld-musl` as `PT_INTERP` | Load the interpreter, `AT_BASE`, file-backed private `mmap`, a tiny `/proc/self/{maps,exe}` and `/proc/meminfo`, `execve` of another Linux ELF |
| **3** | Busybox `ash` running a script; a threaded musl program | `fork` / `clone` with copy-on-write, `wait4`, `exit` reaping, `futex`, robust lists, `CLONE_VM` threads, real `set_tid_address` wakeup |
| **4** | Two Linux processes talking; an X11 client can open its socket | `pipe`, `AF_UNIX` `SOCK_STREAM` and `SOCK_DGRAM`, `socketpair`, `poll` / `ppoll`, `eventfd`, `timerfd`, `memfd_create` |
| **5** | An interactive shell | A pty pair, termios (`TCGETS` / `TCSETS` for real), `TIOCSCTTY`, `SIGINT` / `SIGCHLD` / `SIGTSTP` / `SIGWINCH` delivery, job-control process groups |
| **6** | TweakWin's Linux backend on the framebuffer, software Vulkan or KMS | DRM/KMS ioctl subset on a device node, evdev backed by the existing HID path, DMA-BUF or dumb-buffer `mmap`. Blocked on the GPU driver for anything past a dumb framebuffer |
| **7** | The rest of the old userland | `AF_INET` if the network stack exists, `inotify`, `getrandom` from a real source, `pidfd`, `io_uring` only if something measured needs it |

Milestone 2 is the one that makes "run the old TweakWin binary" possible
at all. Milestone 4 is the one that lets it talk to a display. Milestone
6 is the one that lets it drive the GPU directly. Doing 6 before 2
produces a device node with nothing to open it.

## What runs now

On a normal `make qemu` boot, after native `init` is created, the kernel
starts four Linux processes from the TweakFS root if the files are there
(they are on `build/data.img`; they are not required to boot a machine
that has no such files):

| Program | How it is built | What it has to do |
|---|---|---|
| `TweakOS/System/linux-hello` | `musl-gcc -static` of `user/linux/hello.c` | write `LINUX_HELLO_OK` |
| `TweakOS/System/linux-basics` | `musl-gcc -static` of `user/linux/basics.c` | `uname` says Linux/x86_64, `clock_gettime(CLOCK_MONOTONIC)` works, anonymous `mmap`/`munmap` of two pages, `open`/`read` of `linux-msg.txt` matches `LINUX_CAT_OK`, then write `LINUX_BASICS_OK` |
| `TweakOS/System/linux-busybox` | BusyBox 1.36.1, `allnoconfig` plus `echo`, `cat`, `true`, `false`, `uname`, linked `-static` with `musl-gcc` | argv `busybox echo LINUX_BUSYBOX_OK` and argv `busybox cat /TweakOS/System/linux-msg.txt` |

`make test` classifies the musl hello and busybox as Linux and the native
Rust hello as not Linux. `scripts/qemu.sh` requires the four marker
strings in the serial log of the acceptance boot. A missing demo file is
not an error; a demo that is present and fails to start is logged as
`linux: <name> did not start` and the marker will be absent.

Host tests other than that classifier do not execute Linux user code.
The QEMU boot is the execution test. Page accounting is the same path as
native processes; a Linux exit that disagrees with `reap:` fails the
acceptance boot via the existing `reap: leak` check.

Build dependency: `musl-tools` (for `musl-gcc`) and `bzip2`. The busybox
tarball is downloaded once into `build/cache` and checked against a
pinned sha256. CI installs those packages.

## Decisions worth weighing in on

1. **In-kernel personality.** Recommended and implemented. A user-mode
   loader would not run an unmodified `SYSCALL` without this kernel
   entry anyway. Say if you want the translation moved out later for
   isolation; it can sit on the same process bit.
2. **`ET_EXEC` with no dynamic section is Linux** when loaded through
   `proc_create_elf`. That is what real static musl and busybox are.
   A native freestanding `ET_EXEC` copied to the disk and spawned with
   `PROCESS_SPAWN` would be started as Linux and would fault. Native
   disk programs today are PIE. If you want a native `ET_EXEC` on disk,
   it needs a positive marker (a Tweak note) or the Linux rule needs to
   shrink to "OSABI / GNU note / `PT_INTERP` only" and the static
   toolchain has to start emitting one of those.
3. **`uname` release `6.1.0-tweak`.** Some binaries branch on the
   version. 6.1 is a real long-term line so ordinary checks pass; the
   `-tweak` suffix makes it obvious this is not Linux. Easy to change.
4. **`W^X` stays on** for Linux mappings. A program that needs an
   RWX page (a JIT, some glibc IFUNC stubs) will get `EINVAL`. Worth
   deciding before glibc, which is milestone 2.
5. **Linux writes are `EROFS` in milestone 1.** The acceptance boots
   hash a disk and require it unchanged. A later milestone should allow
   writes on TweakFS only, never on the FAT volumes the laptop boot
   treats as read-only.
6. **Stdio is the kernel console, and a console read is EOF.** A pty
   (milestone 5) is what should replace that for a shell. Until then,
   Linux stdout is mixed into the serial log on purpose, so the boot
   test can see it.
7. **Confirm the audit against the sibling repos.** The priority order
   (TweakWin host backend, then desktop IPC, then the shell, then
   everything else) follows from the architecture you described. A
   pass over `kb_host.c`, the TweakShell process launcher, and
   `TWEAKCOMPAT.md` will either confirm milestone 2–4 or reorder them.
   I could not open those repositories from this environment.

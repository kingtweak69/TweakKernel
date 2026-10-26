# TweakKernel M8 engineering report

Milestone 8 boots **TweakOS Native** on TweakKernel: after the kernel's
checks, a native `init` written in Rust starts from disk, proves the process
model, and starts a session shell on the framebuffer that you can type into.
Branch `develop/m7-acceptance` (it continues M7 on the same branch). Version
`0.8.0-m8`. ABI version stays 2; 0–78 keep their contracts; M8 appends
79–86.

## 1. Implemented

**Native executables.** `PROCESS_SPAWN` loads a static ELF64 (ET_EXEC or a
static PIE with RELATIVE relocations, exactly what rustc's
`x86_64-unknown-none` emits) from any file, passes arguments, environment
and inherited handles through a read-only startup block, and starts it with
System V entry state.

**Pipes.** Byte streams with waitable read and write ends, EOF and
broken-pipe semantics, used for stdout/stderr.

**Keyboard.** An i8042 PS/2 driver on IRQ1 that turns scancode set 1 into
USB HID usages, a 256-event kernel queue with modifier tracking, and
`INPUT_OPEN`/`INPUT_READ`.

**Display.** `DISPLAY_INFO`/`DISPLAY_MAP` hand the UEFI framebuffer to one
owner process as device memory (never freed with the process), pausing the
kernel console. Fixed the console's RGB/BGR inversion found on the way.

**Native userland (`native/`).** `tweak-rt` (runtime), `init`, `tsh`
(session shell), `hello`. Built by `make`, installed into the data volume at
`TweakOS/System/`, and started by the kernel after `M7_OK`.

## 2. Verified

**QEMU (`make qemu`).** The run now types into the session through QEMU's
PS/2 keyboard and screenshots the framebuffer. In order: init starts, runs
`hello world` through a pipe and checks the output and exit code, starts
`tsh`; then typed commands list volumes, list and read files on quoted paths
with spaces, run a native program with arguments (`[exit 3]`), change
directory through an 8.3 alias, run `Hello World.exe` (`[exit 119]`) and
`imports.exe` through the loader DLL (`[exit 120]`), and report an unknown
program. The screenshot (`build/screen.png`, kept as a CI artifact) is
checked for console text. All M0–M7 checks still pass.

**Host.** `tests/test_m8.c`, 412 checks, also under ASan/UBSan/LSan (see
`docs/ACCEPTANCE.md`), plus the earlier suites unchanged (70, 55, 473, 711,
407 and 147 checks). `cargo fmt --check` and `cargo clippy -D warnings` run
in CI on `native/`.

**Not verified.** Real hardware: no USB keyboard driver yet, so a PC without
PS/2 emulation in firmware has no input; framebuffer formats other than
32-bit RGB/BGR are not offered to user space.

## 3. Deliberate limits

- The native root is the FAT32 volume, read-only. TweakFS (your chosen
  native filesystem) is not started; it is the next milestone.
- Any process may open the keyboard and the display; the display has one
  owner. Session-scoped capabilities come with multiple sessions.
- `tsh` is a bring-up console, not TweakShell. TweakShell's portable
  `no_std` crates already build for this target; they need a TweakKernel
  backend and live in a separate (private) repository, so they are not wired
  in yet.
- Native programs are single-threaded (the heap has no lock); no PT_TLS.
- Windows programs' output still goes to the serial log, not the console.

## 4. Next

1. **TweakFS**: on-disk format, `mkfs`, kernel driver with reads and writes,
   then the native root moves onto it.
2. **TweakShell on TweakKernel**: a `backend-tweakkernel` session (pipes and
   the keyboard) and a framebuffer renderer for its draw lists.
3. **TweakPkg core on `tweak-rt`**: read the package database and verify
   `.tweak` packages natively.
4. USB keyboard (xHCI) for real PCs, then SMP.

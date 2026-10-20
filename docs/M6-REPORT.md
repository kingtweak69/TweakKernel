# M6 report: TweakShell on TweakKernel

`0.7.0-m6` on `develop/m6`. The goal was to run TweakShell, the Rust
terminal, on TweakKernel with no Linux underneath. It does: `make shell`
boots straight into TweakShell drawing on the framebuffer, reading the PS/2
keyboard, with `tsh` running in its pane over a terminal channel.

## What was added

* **Wider user window.** Images may fill `[0x400000, stack floor)`; the
  stack sits under `0x0E000000` and its size comes from `PT_GNU_STACK`
  (16 pages by default, at most 8 MiB). The legacy MAP/ANON window moved to
  `0x0E000000`.
* **Framebuffer device** (`FB_ACQUIRE`): the boot framebuffer mapped into
  the caller as a device region; the kernel console steps aside while it is
  owned.
* **PS/2 keyboard** (`kernel/platform/pc/ps2.c`, `INPUT_OPEN/READ`): 8042
  setup, IRQ1, a raw scancode ring, a waitable object.
* **Terminal channels** (`TERM_*`): see SYSCALLS.md.
* **SPAWN_EX / INHERIT_EX**: start a program with handles.
* **tsh** (`user/tsh.c`): a built-in-only shell for the client end, with its
  own line editing, hidden password input and ^C/EOF handling.
* **Shell boot** (`make shell TWEAKSHELL_ELF=…`, `make shell-qemu`): the
  same kernel with the acceptance chain replaced by TweakShell, linked in
  with `.incbin` and restarted if it exits.
* Fixed: the kernel console swapped red and blue (it encoded GOP RGB and BGR
  the wrong way round).

## Verification

* Host suites: M3 70+55, M4 474, M5 711, M6 173, main 154; all again under
  ASan/UBSan (`make test-sanitize`).
* QEMU acceptance (`make qemu`) now ends with `M6_OK TweakKernel 0.7.0-m6`:
  `m6-main` drives `tsh` through a channel (echo, resize, hidden input and
  that the password is never echoed, interrupt, exit status, hang-up), draws
  to and reads back the framebuffer, and reads scancodes that
  `scripts/qemu.sh` types through the QEMU monitor
  (`scripts/qemu_monitor.py`, Python standard library only). The run must
  end with every device released and no leaked objects or pages.
* `make shell-qemu` boots TweakShell, types commands and saves screenshots
  in `build/shell/`.

## Limits

* No filesystem: TweakShell's settings live in memory for the session, and
  programs are kernel images by name (`tsh`), without arguments, working
  directory or environment.
* Software rendering only, no vsync; the framebuffer is mapped write-back
  (fine under QEMU; real hardware will want write-combining).
* US QWERTY only; no mouse yet (PS/2 aux bytes are discarded).
* TweakOS Gothic is proportional, so in TweakShell's monospace grid it
  reads widely spaced. A monospaced cut of Gothic is the fix.
* The kernel side is UP and non-preemptible like the rest of the kernel;
  the SMP notes in ARCHITECTURE.md apply to the new objects too.

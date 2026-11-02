# TweakKernel M11 engineering report

Milestone 11 turns TweakFS snapshots into automatic recovery with **boot
trials**. A change that leaves TweakOS unable to finish booting is undone
by the kernel on the next boot, with nobody at the keyboard. Branch
`develop/m7-acceptance`. Version `0.11.0-m11`. ABI 2; call 96 appended.

## 1. Implemented

- **TweakFS:** two superblock fields, the fallback snapshot and the boots
  left (1..8). Each writable mount counts one boot before anything runs. A
  mount with none left rolls back. A confirmed boot ends the trial. Any
  rollback ends a trial, a scheduled rollback wins over a trial at the same
  mount, and the fallback can't be deleted while the trial runs. fsck and
  `tweakfs.py` check the fields.
- **ABI:** `FS_SNAPSHOT_ROLLBACK` flag `TRIAL` with a boot count;
  `FS_BOOT_CONFIRM` (96); trial state in `TweakSnapshot.flags`. The kernel
  logs counted boots, fallbacks and confirmations.
- **Userland:** `tweak-rt` `fs::trial` and `fs::confirm_boot`. `tsh`
  confirms the boot once it is running with a keyboard, and adds
  `snap trial <name> [boots]`, `snap trial off` and `snap confirm`.

## 2. Verified

- **QEMU, four boots of one disk:** a trial is armed and the session shell
  overwritten. The next boot is counted, init can't start a session, and
  nothing confirms. The boot after that falls back while mounting and comes
  up working, with the shell restored (checked as an ELF file by the host
  tool). Confirming is exercised in that session too.
- **Host:** `test_tfs` 551 checks (trial semantics, power cut while arming),
  `test_m9` 118 checks; every other suite unchanged; sanitizer builds.

## 3. Limits

- "The boot worked" means "the session shell started with a keyboard". A
  system service that fails later in the boot is not noticed yet.
- A boot that never reaches the TweakFS mount (a broken kernel or boot
  loader) is outside what the filesystem can undo. That needs boot-loader
  support (A/B kernels).

## 4. Next

1. TweakPkg on `tweak-rt`: snapshot, install, arm a trial, reboot.
2. Health checks before confirming (services up, not just the shell).
3. TweakShell on TweakKernel.

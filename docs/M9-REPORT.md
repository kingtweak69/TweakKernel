# TweakKernel M9 engineering report

Milestone 9 gives TweakOS Native its own filesystem: **TweakFS**, a
copy-on-write filesystem with atomic, durable commits. The native system
now boots from it and can create, change, rename and delete files that
persist. Branch `develop/m7-acceptance`. Version `0.9.0-m9`. ABI 2; calls
87–91 appended.

## 1. Implemented

- **TweakFS v1** (`kernel/core/tfs.c`, spec in `docs/TWEAKFS.md`): A/B
  superblocks with CRC; the inode table and the bitmap are files rooted in
  the superblock; 12 direct plus single, double and triple indirect
  pointers; variable-length directory entries; case-preserving,
  ASCII-case-insensitive names; one atomic transaction per call; full fsck.
- **Independent tool** (`scripts/tweakfs.py`): mkfs (builds the root
  volume), check, ls, cat. The build uses it, and the tests use it to check
  what the kernel and the C tests wrote.
- **Kernel integration:** NVMe Write and Flush; TweakFS volumes found by GPT
  partition type; writable file handles (`FS_OPEN` flags); `FILE_WRITE`,
  `FILE_SET_SIZE`, `FS_MKDIR`, `FS_REMOVE`, `FS_RENAME`, `FS_STAT`; open
  files guarded against removal; I/O errors make the volume read-only; CMOS
  RTC for timestamps; init started from the TweakFS root.
- **Userland:** `tweak-rt` gains `File::create/open_with/write_at/append/
  set_len`, `create_dir`, `remove`, `rename`, `stat`, `copy`, and the root
  volume from `TWEAKOS_ROOT`. `tsh` gains `mkdir`, `rm`, `mv`, `cp`, `sum`,
  `stat`, and `>`/`>>` redirection (shell status lines stay on screen).
- The file-object pool grows from 16 to 64.

## 2. Verified

- **QEMU:** the session, typed through the keyboard, creates a directory,
  writes and appends to a file, copies 300 KiB from FAT, checksums both
  copies, renames, deletes and redirects a program's output. After QEMU
  exits, the Python implementation checks the partition the kernel wrote
  and reads the files back.
- **Host:** `test_tfs` 424 checks including the power-cut test (every
  sector-write cut point of six operation types remounts consistent, before
  or after, never between). `test_m9` 69 checks. All earlier suites pass
  unchanged (70, 55, 473, 711, 407, 412, 147). Sanitizer builds of all of them.

## 3. Limits

- No snapshots yet; the format leaves room for them.
- No block cache beyond four entries, no extents, no batching: correct and
  slow for bulk writes.
- No permissions or owners; any process can write any file on TweakFS.
- Directory lookups are linear scans.
- A write is at most 1 MiB per call (one transaction).
- Real hardware has not run the NVMe write path.

## 4. Next

1. Snapshots and boot-time rollback on TweakFS (TweakOS's core promise).
2. TweakShell on TweakKernel in place of `tsh`'s console.
3. TweakPkg core on `tweak-rt`, installing `.tweak` packages onto TweakFS.
4. Batched commits and a real block cache.

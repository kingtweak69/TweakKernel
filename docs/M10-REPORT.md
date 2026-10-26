# TweakKernel M10 engineering report

Milestone 10 adds **snapshots and rollback** to TweakFS. A snapshot of the
whole native root costs nothing when taken. Rolling back to one works
immediately or at the next boot, before anything runs. Branch
`develop/m7-acceptance`. Version `0.10.0-m10`. TweakFS format v2. ABI 2;
calls 92–95 appended.

## 1. Implemented

- **TweakFS v2** (`kernel/core/tfs.c`, spec in `docs/TWEAKFS.md`): a
  snapshot table (up to 64 named snapshots, each a frozen inode-table root)
  and a held map (blocks any snapshot reaches) rooted in the superblock.
  Freeing respects the held map. Rollback adopts a snapshot's tree.
  Deleting recomputes what is still referenced and frees the rest. A
  rollback can be scheduled for the next mount. v1 volumes mount unchanged
  and become v2 with their first snapshot; a v1 driver refuses v2.
- **fsck** checks every snapshot's tree with the same rules as the live
  tree, and the exact held map and bitmap invariants.
- **Syscalls:** `FS_SNAPSHOT_CREATE`, `FS_SNAPSHOT_LIST`,
  `FS_SNAPSHOT_DELETE`, `FS_SNAPSHOT_ROLLBACK` (now, or `AT_BOOT`). An
  immediate rollback is refused while files on the volume are open.
- **Userland:** `tweak-rt` `fs::snapshots`, `find_snapshot`,
  `create_snapshot`, `delete_snapshot`, `rollback`, `rollback_at_boot`.
  `tsh` adds `snap [N:] [list | create | delete | rollback [--boot] |
  cancel]`, with dates shown.
- **Tool:** `tweakfs.py` checks v2, lists snapshots (`snaps`) and reads
  inside them (`ls`/`cat --snap NAME`).

## 2. Verified

- **QEMU, two boots of one disk:** the first session takes a snapshot,
  changes files, rolls back, deletes a second snapshot and schedules a
  rollback; the host tool then checks the v2 volume and the schedule. The
  second boot logs the rollback at mount, and its session confirms the
  file made after scheduling is gone. The tool checks the disk again.
- **Host:** `test_tfs` 516 checks: snapshot semantics against a model,
  space accounting, the boot-time rollback, limits, a 400-step random run
  with fsck after every step, corruption detection, and the power-cut test
  over ten operation types (including snapshot create, delete, rollback and
  schedule) with a snapshot present. `test_m9` 102 checks including the
  M10 calls. All other suites pass unchanged (70, 55, 473, 711, 407, 412,
  147). Sanitizer builds of all of them.

## 3. Limits

- No kernel access to files inside a snapshot (the tool has it), and no
  rollback of a single file.
- Deleting a snapshot walks the live tree and every other snapshot: O(used
  blocks), with two in-memory bitmaps of the volume (32 KiB per GiB).
- Immediate rollback needs no open files on the volume; with a long-running
  program holding files open, schedule it for the next boot instead.
- The M9 limits remain: tiny cache, no batching, no permissions.

## 4. Next

1. TweakPkg on `tweak-rt`: take a snapshot before every install or
   upgrade, and schedule the rollback if the next boot fails to confirm.
2. A boot-success handshake: init marks the boot good, the kernel
   schedules the rollback before init otherwise.
3. TweakShell on TweakKernel.
4. Read-only access to snapshot contents (`2:/.snapshots/NAME/...`).

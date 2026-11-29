# TweakFS

TweakFS is the native TweakOS filesystem: copy-on-write with atomic,
durable commits. Version 1 (M9) is the base format; version 2 (M10) adds
snapshots and rollback, and differs from v1 only in superblock fields that
v1 leaves zero. It is implemented twice, independently:
`kernel/core/tfs.c` (the kernel) and `scripts/tweakfs.py` (build and
check tool). Each validates the other's output in the test suite.

## Guarantees

- **Atomic operations.** Every mutating call (create, write of up to 1 MiB,
  truncate, remove, rename, mkdir) is one transaction. After a crash at any
  point, the volume mounts consistent and shows either the state before the
  operation or the state after it. The host tests check this by cutting the
  power after every possible sector write of each operation, including in
  the middle of the superblock write.
- **Durability.** A call returns only after its data and the new superblock
  have been written and flushed (NVMe Flush).
- **Self-checking.** Superblocks carry a CRC-32. `tfs_fsck` (kernel) and
  `tweakfs.py check` (tool) verify the whole committed state: every
  reachable block is in range and used once, the bitmap marks exactly those
  blocks, directory entries name live inodes exactly once, and the free
  count is right.
- **Snapshots cost nothing up front.** Taking one copies a 256-byte inode
  and marks the blocks it references; only blocks the live tree changes
  afterwards take new space. Rollback, delete and taking a snapshot are
  each one transaction with the same crash guarantees.
- **Fail-stop on I/O errors.** A failed device write or flush makes the
  volume read-only for the rest of the boot; what is on disk stays
  consistent.

## Layout

All integers little-endian. Blocks are 4096 bytes; block numbers are 64-bit.

| Block | Content |
|---|---|
| 0, 1 | Superblock slots A and B |
| everything else | reachable from the superblock |

### Superblock (one block)

| Offset | Size | Field |
|---|---|---|
| 0 | 8 | magic `TWEAKFS1` |
| 8 | 4 | version (1, or 2 once a snapshot has been taken) |
| 12 | 4 | block size (4096) |
| 16 | 8 | total blocks |
| 24 | 8 | generation (commit counter) |
| 32 | 8 | free blocks |
| 40 | 4 | inode allocation hint |
| 44 | 4 | flags (0) |
| 48 | 16 | volume id |
| 64 | 32 | label (NUL-padded) |
| 96 | 8 | v2: next snapshot id (ids start at 1 and are never reused) |
| 104 | 8 | v2: snapshot to roll back to at the next mount, 0 none |
| 112 | 4 | v2: number of snapshots |
| 120 | 8 | v2: fallback snapshot of a boot trial, 0 none |
| 128 | 4 | v2: boots the trial may still start (0..8) |
| 256 | 256 | inode of the **inode table** |
| 512 | 256 | inode of the **free-block bitmap** |
| 768 | 256 | v2: inode of the **held map** (type 0 when there are no snapshots) |
| 1024 | 256 | v2: inode of the **snapshot table** (type 0 when there are none) |
| 4092 | 4 | CRC-32 (IEEE) of bytes 0..4091 |

Commit *g* writes the superblock to slot *g* mod 2. Mount reads both and uses
the valid one (magic, version, sizes, CRC) with the higher generation. A v1
superblock must have every v2 field zero; a v1 driver refuses version 2, so
it can never free blocks a snapshot still needs.

### Inodes (256 bytes)

| Offset | Size | Field |
|---|---|---|
| 0 | 2 | type: 0 free, 1 file, 2 directory |
| 2 | 2 | flags (0) |
| 4 | 4 | link count (1; no hard links in v1) |
| 8 | 8 | size in bytes (directories: a multiple of 4096) |
| 16 | 8 | modification time (Unix seconds, 0 if unknown) |
| 24 | 8 | change time |
| 32 | 8 | generation of the last change (reserved for snapshots) |
| 40 | 96 | 12 direct block pointers |
| 136 | 8 | single-indirect pointer (512 pointers) |
| 144 | 8 | double-indirect pointer |
| 152 | 8 | triple-indirect pointer |
| 160 | 96 | reserved (zero) |

A pointer of 0 is a hole that reads as zeros. The largest file is
(12 + 512 + 512² + 512³) blocks, about 513 GiB. A file never maps blocks at or
beyond `ceil(size / 4096)`.

The **inode table** is a file of 256-byte inodes; inode *n* is at byte
*n* × 256. Inode 0 is never used and inode 1 is the root directory. The
table grows a block (16 inodes) at a time.

The **bitmap** is a file with one bit per block, LSB first: bit *b* is set when
block *b* is in use. Blocks 0 and 1 count as used. A hole in the bitmap
reads as zeros: those blocks are free.

**Growing** (0.20.1): when the partition is larger than the volume (an
image written onto a bigger VPS disk; the kernel first grows the GPT, see
`part_gpt_grow`), the kernel grows the volume at mount in one transaction:
the bitmap (and the held map) get longer, the new part as a hole, any bits
past the old end in the old last bitmap block are cleared, and the total
and free counts go up. Nothing is written for the new space, so growing to
hundreds of GiB takes no time. The host tests cut the power after every
write of a grow.

### Directories

A directory is a file of 4096-byte blocks. Each block is a chain of entries
that exactly covers the block:

| Offset | Size | Field |
|---|---|---|
| 0 | 4 | inode (0 = free slot) |
| 4 | 2 | record length (multiple of 8, ≥ 8 + name length) |
| 6 | 1 | name length (1..255) |
| 7 | 1 | type (1 file, 2 directory) |
| 8 | n | name, UTF-8, not NUL-terminated |

`.` and `..` are not stored. Names may hold any bytes except `/`, `\`, NUL
and other control characters, and may not be `.` or `..`. Lookups compare
ASCII case-insensitively and names keep their case. A directory cannot hold
two names that differ only in ASCII case.

## Snapshots (v2)

A snapshot is a record in the **snapshot table**, a file of 512-byte
records (8 per block; id 0 marks a free slot):

| Offset | Size | Field |
|---|---|---|
| 0 | 8 | id |
| 8 | 8 | generation of the commit that created it |
| 16 | 8 | creation time (Unix seconds) |
| 24 | 8 | blocks it referenced when taken |
| 32 | 4 | inode allocation hint |
| 36 | 2 | name length (1..63) |
| 38 | 2 | flags (0) |
| 64 | 64 | name (file-name rules, unique ignoring ASCII case) |
| 256 | 256 | the **inode table inode** at that commit |

The record's inode table inode is the root of a complete, frozen tree: the
inode table and through it every file and directory, exactly as they were.
At most 64 snapshots exist at once.

The **held map** is a file shaped like the bitmap: bit *b* is set when block
*b* is reachable from any snapshot's tree. The bitmap marks the live tree's
blocks plus the held blocks. So:

- **Taking a snapshot** sets the held bit of every block of the live inode
  table tree and stores the table's inode in a record. Nothing is copied.
- **Changing the live tree** works as before: a committed block is copied
  before it changes and the old one is released. At commit a released block
  is cleared in the bitmap only if it is not held, so the snapshot's copy
  stays intact.
- **Rolling back** releases every block of the live inode table tree (held
  ones stay allocated) and puts the snapshot's inode table inode into the
  superblock. All of the snapshot's blocks are held, so later changes copy
  them. The snapshot stays and can be rolled back to again.
- **Deleting** a snapshot computes, in memory, the blocks still reachable
  from the live tree and from the other snapshots, releases every held block
  in neither, and rewrites the held map from the other snapshots alone.
  When the last snapshot goes, the held map and the table are freed and
  their inodes zeroed.
- **Rollback at the next mount**: the superblock records the snapshot id.
  Mounting a writable volume performs that rollback as its first
  transaction, before anything reads the volume, then clears the field. A
  read-only mount leaves it set. The scheduled snapshot cannot be deleted
  until the rollback happens or is cancelled.

- **Boot trial**: the superblock names a fallback snapshot and a number of
  boots *n* (1..8). Each writable mount with boots left takes one, in a
  transaction committed before anything runs, so a boot that hangs, crashes
  or loses power still counts. A mount that finds none left rolls back to
  the fallback. Confirming a boot (the session calls it once it is up)
  ends the trial and keeps the changes. A scheduled rollback takes priority
  at the same mount, and any rollback ends a trial. The fallback snapshot
  cannot be deleted while the trial runs.

A rollback replaces inode numbers wholesale, so the kernel refuses it while
any file on the volume is open; the boot-time form has no open files by
construction.

The check adds: every snapshot's tree passes the same checks as the live
tree (on its own: snapshots share blocks with each other and with the live
tree), records are valid and unique, the count matches, the held map marks
exactly the union of the snapshots' blocks, the bitmap marks exactly the
live tree's blocks plus the held ones, and a scheduled rollback names an
existing snapshot, and a trial names an existing snapshot.

## Transactions

Inside a transaction, a block allocated by this transaction may be changed
in place. Changing a committed block means allocating a new block, copying,
and updating the parent pointer, all the way up to the superblock's inode
table or bitmap inode. The old block is released, but it can't be reused
until the commit, because the committed tree still references it.

Commit:
1. Apply allocations and releases to the bitmap. Its own copy-on-write
   allocates and releases blocks too, so this repeats until nothing changes.
2. Write every new block, then flush.
3. Write the superblock (generation + 1, new CRC) to the other slot, then
   flush.

Blocks released by commit *g* + 1 are still referenced by generation *g*.
They become reusable only after commit *g* + 1 is durable, so a crash
during commit *g* + 2 can always fall back to *g* + 1.

## Not yet

Reading files inside a snapshot from the kernel (the tool can: `tweakfs.py
cat --snap NAME`), rolling back a single file or directory, checksums on
data and metadata blocks beyond the superblock, hard links, extended
attributes, permissions and owners, a block cache, and extents (a large
file costs one pointer per block). Deleting a snapshot needs two in-memory
bitmaps of the volume (32 KiB per GiB).

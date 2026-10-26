# TweakFS v1

TweakFS is the native TweakOS filesystem. Version 1 is copy-on-write with
atomic, durable commits. It is implemented twice, independently:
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
| 8 | 4 | version (1) |
| 12 | 4 | block size (4096) |
| 16 | 8 | total blocks |
| 24 | 8 | generation (commit counter) |
| 32 | 8 | free blocks |
| 40 | 4 | inode allocation hint |
| 44 | 4 | flags (0) |
| 48 | 16 | volume id |
| 64 | 32 | label (NUL-padded) |
| 256 | 256 | inode of the **inode table** |
| 512 | 256 | inode of the **free-block bitmap** |
| 4092 | 4 | CRC-32 (IEEE) of bytes 0..4091 |

Commit *g* writes the superblock to slot *g* mod 2. Mount reads both and uses
the valid one (magic, version, sizes, CRC) with the higher generation.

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
block *b* is in use. Blocks 0 and 1 count as used.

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

## Not in v1

Snapshots and rollback (the copy-on-write design and the generation fields
are there for them), checksums on data and metadata blocks beyond the
superblock, hard links, extended attributes, permissions and owners, a
block cache, and extents (a large file costs one pointer per block).

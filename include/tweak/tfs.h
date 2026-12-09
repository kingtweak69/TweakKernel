#pragma once

#include "tweak/types.h"

/* TweakFS: the native TweakOS filesystem (v1 in M9, v2 adds snapshots in M10).
 *
 * Copy-on-write with atomic commits. Live blocks are never overwritten:
 * every change writes new blocks, then one of two superblocks (slot =
 * generation mod 2) is rewritten with a CRC. Mount takes the valid
 * superblock with the highest generation, so a crash at any point leaves
 * either the previous or the new state, never a mix. Each mutating call is
 * one transaction (write, flush, superblock, flush).
 *
 * Layout (4 KiB blocks, little-endian):
 *   block 0, 1    superblocks A and B
 *   everything else is reachable from the superblock: the inode table and
 *   the free-block bitmap are themselves files whose inodes are embedded in
 *   the superblock; file data, directories and pointer blocks hang off
 *   inodes (12 direct, single, double and triple indirect pointers).
 *
 * Names are 1..255 bytes of UTF-8 without '/', '\', NUL or control
 * characters; lookups are case-insensitive for ASCII and names are
 * case-preserving (Windows programs expect this). Directories hold
 * variable-length entries; "." and ".." are not stored.
 *
 * Snapshots (v2). A snapshot is a frozen copy of the inode table's root
 * inode: the whole tree under it is kept read-only while the snapshot
 * exists, so taking one copies 256 bytes and costs no space until the live
 * tree changes. The `held` file marks every block reachable from any
 * snapshot; a block the live tree lets go of is only freed when it is not
 * held. Rolling back points the live inode table at a snapshot's; deleting
 * a snapshot recomputes `held` and frees what nothing references any more.
 * A rollback can also be scheduled for the next mount (a bad update undone
 * before anything runs), or made conditional: a trial names a fallback
 * snapshot and a number of boots; each mount uses one up, a confirmed boot
 * ends the trial, and a mount with none left rolls back. A volume becomes v2 with its first snapshot; a v1
 * driver refuses it.
 *
 * Concurrency: UP, non-preemptible; one volume's state is touched by one
 * call at a time. SMP needs a per-volume lock around every entry point.
 */

#define TFS_BLOCK 4096u
#define TFS_SECTORS_PER_BLOCK 8u
#define TFS_MAGIC "TWEAKFS1"
#define TFS_VERSION 2u     /* written by this driver once snapshots exist; 1 is read too */
#define TFS_SNAP_MAX 64u
#define TFS_SNAP_NAME_MAX 63u
#define TFS_TRIAL_MAX 8u
#define TFS_INODE_BYTES 256u
#define TFS_INODES_PER_BLOCK (TFS_BLOCK / TFS_INODE_BYTES)
#define TFS_PTRS (TFS_BLOCK / 8u)
#define TFS_DIRECT 12u
#define TFS_ROOT_INO 1u
#define TFS_NAME_MAX 255u
#define TFS_PATH_MAX 1024u
#define TFS_MAX_INODES (1u << 24)

enum { TFS_FREE = 0, TFS_FILE = 1, TFS_DIR = 2 };

enum {
    TFS_OK = 0,
    TFS_E_NOENT = -1,
    TFS_E_PATH = -2,    /* bad name, file used as directory, ".." */
    TFS_E_IO = -3,      /* device read/write/flush failed */
    TFS_E_CORRUPT = -4, /* the volume contradicts itself */
    TFS_E_NOTTFS = -5,  /* mount: no valid superblock */
    TFS_E_EXIST = -6,   /* create: already exists */
    TFS_E_NOSPC = -7,   /* no free block or inode */
    TFS_E_NOTEMPTY = -8,
    TFS_E_ISDIR = -9,   /* file operation on a directory */
    TFS_E_NOTDIR = -10,
    TFS_E_ROFS = -11,   /* mounted read-only */
    TFS_E_NOMEM = -12,  /* kernel memory for the transaction */
    TFS_E_BUSY = -13,   /* remove/replace of an open file; delete of the scheduled snapshot */
};

typedef struct {
    u16 type;
    u16 flags;
    u32 links;
    u64 size;
    u64 mtime;
    u64 ctime;
    u64 generation;
    u64 direct[TFS_DIRECT];
    u64 ind;
    u64 dind;
    u64 tind;
    u8 reserved[96];
} TfsInode;
_Static_assert(sizeof(TfsInode) == TFS_INODE_BYTES, "TfsInode is 256 bytes");

typedef struct {
    char magic[8];
    u32 version;
    u32 block_size;
    u64 blocks;
    u64 generation;
    u64 free_blocks;
    u32 inode_hint;
    u32 flags;
    u8 uuid[16];
    char label[32];
    u64 snap_next;    /* v2: next snapshot id (ids start at 1, never reused) */
    u64 rollback_to;  /* v2: snapshot to roll back to at the next mount, 0 none */
    u32 snap_count;   /* v2: live records in the snapshot table */
    u32 reserved_v2;
    u64 trial_snap;   /* v2: fallback snapshot of an unconfirmed trial, 0 none */
    u32 trial_left;   /* v2: boots the trial may still start before it falls back */
    u32 reserved_v2b;
    u8 reserved0[120];
    TfsInode itab;  /* the inode table, a file of 256-byte inodes */
    TfsInode bmap;  /* the free-block bitmap, one bit per block */
    TfsInode held;  /* v2: blocks reachable from any snapshot, one bit per block (type 0: none) */
    TfsInode snaps; /* v2: the snapshot table, a file of TfsSnap records (type 0: none) */
    u8 reserved1[TFS_BLOCK - 1280 - 4];
    u32 crc;
} TfsSuper;
_Static_assert(sizeof(TfsSuper) == TFS_BLOCK, "TfsSuper is one block");

/* A snapshot table record (512 bytes, 8 per block; id 0 is a free slot). */
typedef struct {
    u64 id;
    u64 generation; /* the commit that created it */
    u64 time;       /* creation, Unix seconds */
    u64 blocks;     /* blocks it referenced when it was taken */
    u32 inode_hint;
    u16 name_len;
    u16 flags;      /* 0 */
    u8 reserved0[24];
    char name[64];  /* NUL-padded, 1..63 bytes */
    u8 reserved1[128];
    TfsInode itab;  /* the inode table root at that commit */
} TfsSnap;
_Static_assert(sizeof(TfsSnap) == 512, "TfsSnap is 512 bytes");
#define TFS_SNAPS_PER_BLOCK (TFS_BLOCK / sizeof(TfsSnap))

typedef struct {
    void *ctx;
    int (*read)(void *ctx, u64 lba, u32 count, void *buf);
    int (*write)(void *ctx, u64 lba, u32 count, const void *buf); /* 0: read-only device */
    int (*flush)(void *ctx);
    u64 (*now)(void); /* seconds since the Unix epoch, or 0 */
} TfsDev;

#define TFS_HASH 256u

typedef struct TfsBuf {
    u64 blk;
    u8 *data;
    struct TfsBuf *next;
    u32 op;    /* the operation that added it (batched transactions) */
    u32 saved; /* the last operation that saved an undo copy of it */
} TfsBuf;

/* 0.21 batching: what one operation changed in a transaction that already
 * holds earlier operations, so a failing one undoes only itself. */
typedef struct {
    TfsBuf *b;
    u8 *copy; /* the contents before; 0: b was dropped from the table */
} TfsUndo;

typedef struct {
    u64 *v;
    u32 n;
    u32 cap;
    u64 *hash; /* open-addressing set of v[] (0 = empty slot) */
    u32 hcap;
} TfsList;

typedef struct {
    TfsDev dev;
    u64 base;      /* partition start LBA */
    u64 blocks;
    int writable;
    TfsSuper sb;   /* working copy (== committed outside a transaction) */
    TfsSuper committed;
    /* transaction state */
    int in_txn;
    TfsBuf *dirty[TFS_HASH]; /* blocks allocated in this transaction */
    u32 ndirty;
    TfsList allocs;      /* allocated in this txn, bitmap not yet updated */
    TfsList frees;       /* committed blocks released by this txn */
    u64 alloc_hint;
    u64 grown;           /* blocks this txn adds to the volume (tfs_grow) */
    /* 0.21 batching (tfs_batch): successful operations leave the
     * transaction open (pending) and tfs_sync commits them all at once, so
     * many small writes cost one commit (USB sticks: tens of milliseconds
     * each). Each operation after the first can be undone alone. */
    u32 batch_max;       /* dirty blocks that force a commit; 0: no batching */
    int pending;         /* successful operations not yet committed */
    u32 op;
    int undo_on;
    TfsUndo *undo;
    u32 nundo, capundo;
    TfsSuper op_sb;
    u32 op_frees;
    u64 op_grown, op_hint;
    /* read cache: the last few committed blocks */
    u64 cache_blk[4];
    u8 *cache_data[4];
    u32 cache_next;
    /* 0.20.2: committed blocks as on the device, TFS_BC_SETS x TFS_BC_WAYS
     * (8 MB): directory and metadata reads came from the disk every time
     * (tens of milliseconds per path on a VPS). Write-through. */
    u64 *bc_blk;
    u8 **bc_data;
    u32 *bc_used;
    u32 bc_clock;
    u32 bc_sets; /* the read cache: bc_sets sets of TFS_BC_WAYS blocks */
    u64 commits;
    /* the rollback this mount performed (scheduled or a failed trial): its
     * id and result; and whether this boot is a trial (boots left) */
    u64 boot_rollback;
    int boot_rollback_rc;
    int boot_trial_failed;
    int boot_trial_left; /* -1: not a trial boot */
} TfsVol;

typedef struct {
    u32 ino;
    u32 type;
    u64 size;
    u64 mtime;
} TfsStat;

int tfs_mount(TfsVol *v, const TfsDev *dev, u64 base_lba, u64 sectors, int writable);
/* Grows a mounted volume to `sectors` (its grown partition); 0 when there
 * was nothing to do. *old_blocks: the size before. */
int tfs_grow(TfsVol *v, u64 sectors, u64 *old_blocks);
void tfs_unmount(TfsVol *v);
/* Batching: commit when `max_dirty` blocks are pending (0 turns it off).
 * tfs_sync commits what is pending (0 when nothing is, or done). */
void tfs_batch(TfsVol *v, u32 max_dirty);
int tfs_sync(TfsVol *v);
/* Resolves a volume-relative path ("" or "/" is the root). */
int tfs_lookup(TfsVol *v, const char *path, u64 len, TfsStat *out);
int tfs_stat(TfsVol *v, u32 ino, TfsStat *out);
i64 tfs_read(TfsVol *v, u32 ino, u64 off, void *buf, u64 len);
/* Entry `index` of a directory: 1 and *out/name filled, 0 past the end. */
int tfs_readdir(TfsVol *v, u32 dir, u32 index, TfsStat *out, char *name, u32 cap);
/* The first live entry at or after position `cookie` (0 = the start) in
 * slot order: 1 with *next set to the cookie that resumes after it, 0 at
 * the end. Slot positions never move (removing an entry leaves a hole),
 * so a listing that resumes by cookie returns every entry that stays in
 * the directory exactly once, whatever is removed meanwhile (0.16.7). */
int tfs_readdir_cookie(TfsVol *v, u32 dir, u32 cookie, TfsStat *out, char *name, u32 cap, u32 *next);

/* Each of these is one atomic transaction. */
int tfs_create(TfsVol *v, const char *path, u64 len, u32 type, int exclusive, TfsStat *out);
i64 tfs_write(TfsVol *v, u32 ino, u64 off, const void *buf, u64 len);
int tfs_truncate(TfsVol *v, u32 ino, u64 size);
/* busy(ctx, ino) returns nonzero for inodes that must not be freed. */
typedef int (*TfsBusyFn)(void *ctx, u32 ino);
int tfs_remove(TfsVol *v, const char *path, u64 len, TfsBusyFn busy, void *bctx);
int tfs_rename(TfsVol *v, const char *from, u64 flen, const char *to, u64 tlen, TfsBusyFn busy, void *bctx);

/* Snapshots (each mutation is one atomic transaction). Names follow the
 * file name rules, are at most TFS_SNAP_NAME_MAX bytes and are unique
 * (ASCII case-insensitive). */
typedef struct {
    u64 id;
    u64 generation;
    u64 time;
    u64 blocks;
    char name[64];
    int scheduled; /* the rollback scheduled for the next mount */
    int trial;     /* the fallback of the running trial */
    u32 trial_left;
} TfsSnapInfo;
int tfs_snap_create(TfsVol *v, const char *name, u64 len, u64 *id);
/* The index-th snapshot in table order: 1 and *out filled, 0 past the end. */
int tfs_snap_list(TfsVol *v, u32 index, TfsSnapInfo *out);
int tfs_snap_find(TfsVol *v, const char *name, u64 len, TfsSnapInfo *out);
int tfs_snap_delete(TfsVol *v, u64 id);
/* Makes the live tree the snapshot's (the snapshot stays). Inode numbers
 * then name the snapshot's files: callers must hold no open inode. */
int tfs_snap_rollback(TfsVol *v, u64 id);
/* Rolls back at the next mount (0 cancels). */
int tfs_snap_schedule(TfsVol *v, u64 id);
/* Starts a trial: the next `boots` mounts (1..TFS_TRIAL_MAX) run normally,
 * each using one up; the mount after them rolls back to `id` unless a boot
 * was confirmed first. id 0 ends a trial. Any rollback also ends it. */
int tfs_snap_trial(TfsVol *v, u64 id, u32 boots);
/* The running boot is good: ends the trial. 1 if one was running, else 0. */
int tfs_boot_confirm(TfsVol *v);

/* Full consistency check of the committed state: every reachable block is
 * in range, used once and marked in the bitmap; the bitmap marks nothing
 * else; directory entries name live inodes; link counts and the free count
 * agree. v2: every snapshot's tree passes the same checks, `held` marks
 * exactly the blocks of all snapshots, and the bitmap marks the live tree
 * plus the held blocks. Fills counts; returns TFS_OK or TFS_E_CORRUPT
 * (reason in *why). */
typedef struct {
    u64 used_blocks;
    u64 snapshots;
    u64 held_blocks;
    u64 files;
    u64 dirs;
    u64 bytes;
    const char *why;
} TfsCheck;
int tfs_fsck(TfsVol *v, TfsCheck *out);

u32 tfs_crc32(const void *data, u64 len);
const char *tfs_strerror(int err);

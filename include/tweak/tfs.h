#pragma once

#include "tweak/types.h"

/* TweakFS v1: the native TweakOS filesystem (M9).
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
 * Snapshots (the reason for copy-on-write) are not in v1: the format
 * reserves the inode generation field for the block-birth bookkeeping they
 * need.
 *
 * Concurrency: UP, non-preemptible; one volume's state is touched by one
 * call at a time. SMP needs a per-volume lock around every entry point.
 */

#define TFS_BLOCK 4096u
#define TFS_SECTORS_PER_BLOCK 8u
#define TFS_MAGIC "TWEAKFS1"
#define TFS_VERSION 1u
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
    TFS_E_BUSY = -13,   /* remove/replace of an open file */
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
    u8 reserved0[160];
    TfsInode itab; /* the inode table, a file of 256-byte inodes */
    TfsInode bmap; /* the free-block bitmap, one bit per block */
    u8 reserved1[TFS_BLOCK - 768 - 4];
    u32 crc;
} TfsSuper;
_Static_assert(sizeof(TfsSuper) == TFS_BLOCK, "TfsSuper is one block");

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
} TfsBuf;

typedef struct {
    u64 *v;
    u32 n;
    u32 cap;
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
    /* read cache: the last few committed blocks */
    u64 cache_blk[4];
    u8 *cache_data[4];
    u32 cache_next;
    u64 commits;
} TfsVol;

typedef struct {
    u32 ino;
    u32 type;
    u64 size;
    u64 mtime;
} TfsStat;

int tfs_mount(TfsVol *v, const TfsDev *dev, u64 base_lba, u64 sectors, int writable);
void tfs_unmount(TfsVol *v);
/* Resolves a volume-relative path ("" or "/" is the root). */
int tfs_lookup(TfsVol *v, const char *path, u64 len, TfsStat *out);
int tfs_stat(TfsVol *v, u32 ino, TfsStat *out);
i64 tfs_read(TfsVol *v, u32 ino, u64 off, void *buf, u64 len);
/* Entry `index` of a directory: 1 and *out/name filled, 0 past the end. */
int tfs_readdir(TfsVol *v, u32 dir, u32 index, TfsStat *out, char *name, u32 cap);

/* Each of these is one atomic transaction. */
int tfs_create(TfsVol *v, const char *path, u64 len, u32 type, int exclusive, TfsStat *out);
i64 tfs_write(TfsVol *v, u32 ino, u64 off, const void *buf, u64 len);
int tfs_truncate(TfsVol *v, u32 ino, u64 size);
/* busy(ctx, ino) returns nonzero for inodes that must not be freed. */
typedef int (*TfsBusyFn)(void *ctx, u32 ino);
int tfs_remove(TfsVol *v, const char *path, u64 len, TfsBusyFn busy, void *bctx);
int tfs_rename(TfsVol *v, const char *from, u64 flen, const char *to, u64 tlen, TfsBusyFn busy, void *bctx);

/* Full consistency check of the committed state: every reachable block is
 * in range, used once and marked in the bitmap; the bitmap marks nothing
 * else; directory entries name live inodes; link counts and the free count
 * agree. Fills counts; returns TFS_OK or TFS_E_CORRUPT (reason in *why). */
typedef struct {
    u64 used_blocks;
    u64 files;
    u64 dirs;
    u64 bytes;
    const char *why;
} TfsCheck;
int tfs_fsck(TfsVol *v, TfsCheck *out);

u32 tfs_crc32(const void *data, u64 len);
const char *tfs_strerror(int err);

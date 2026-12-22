#pragma once

#include "tweak/fat.h"
#include "tweak/kobject.h"

/* Native I/O substrate (M5): a file object model with one concrete backend
 * (an in-memory RAM file) and an I/O completion queue object. The kernel has
 * no storage driver; the RAM backend gives real read/write/seek/size and an
 * asynchronous-submit representation so TweakWin can build file handles and
 * IOCP-style completion without the kernel pretending to have a filesystem.
 *
 * Offsets are explicit per operation (no per-handle file pointer), so there
 * is no shared mutable position to race on. Path policy stays in userspace.
 *
 * Concurrency: UP, non-preemptible. SMP needs a per-file lock across the
 * data buffer and size, and a per-completion lock across the ring (ordered
 * after the dispatcher lock), as noted in ARCHITECTURE.md.
 */

#define FILE_CAP 1024 /* Chromium (the Claude app) keeps many cache and database files open (was 64; M9: 16) */
#define FILE_MAX_BYTES (1ULL << 20) /* 1 MiB per RAM file */
#define COMPLETION_CAP 512 /* several per browser process, one per Node.js program and thread pool (was 64) */
#define COMPLETION_Q 256 /* 0.20.2: a Node.js event loop gets bursts (was 32); TweakWin waits for room */

/* M7: a file is either a RAM buffer (FILE_CREATE) or a read-only file on a
 * mounted volume (FS_OPEN). Volume files keep their FAT node, including its
 * sequential-read cursor, so streaming reads do not rewalk the chain. */
#define FILE_RAM 0u
#define FILE_VOLUME 1u /* FAT, read-only */
#define FILE_TFS 2u    /* M9: TweakFS; writable when opened for write */

typedef struct KFile {
    KObject obj;
    u8 *data;
    u64 size;
    u64 cap;
    u32 backend;
    u32 volume;
    FatNode node;
    u32 ino; /* FILE_TFS */
} KFile;

/* One completion record. Mirrors nothing in Win32 ABI: these are our fields. */
typedef struct {
    u64 key;    /* user context supplied at submit/post */
    i64 status; /* >= 0 bytes transferred, or a negative TWEAK_ERR_* */
    u64 info;   /* request id for I/O completions, else user value */
    u64 reserved;
} IoCompletion;

typedef struct KCompletion {
    KObject obj;
    u32 head;
    u32 count;
    IoCompletion q[COMPLETION_Q];
} KCompletion;

/* Files. Lengths are bounded; reads/writes use explicit offsets and copy
 * through the user-copy routines (cr3), validating every page. */
KFile *file_create(u64 initial, u64 cap, int *err);
i64 file_read(KFile *f, u64 cr3, u64 user, u64 len, u64 offset);
i64 file_write(KFile *f, u64 cr3, u64 user, u64 len, u64 offset);
void file_info(KFile *f, u64 *size, u64 *cap);
/* M7: opens path on a mounted volume. Directories are refused (INVAL).
 * M9: flags are TWEAK_OPEN_* (WRITE needs a writable volume). */
KFile *file_open_volume(u32 volume, const char *path, u64 len, u32 flags, int *err);
/* M9: resizes a RAM file (within its capacity) or a TweakFS file. */
int file_set_size(KFile *f, u64 size);
/* M9: is a TweakFS inode open as a file? (removal/replacement is refused) */
/* Is inode `ino` (0: any inode) of a TweakFS volume open? */
int file_tfs_open(u32 volume, u32 ino);
/* M7: kernel-buffer read from either backend. Returns bytes or -TWEAK_ERR_*. */
i64 file_read_kernel(KFile *f, u64 offset, void *buf, u64 len);
u32 file_live_count(void);

/* Completion queues. */
KCompletion *completion_create(int *err);
/* Posts a record; -1 when the ring is full (the object is signaled on success). */
int completion_post(KCompletion *c, u64 key, i64 status, u64 info);
/* Dequeues the oldest record into *out; -1 when empty. */
int completion_dequeue(KCompletion *c, IoCompletion *out);
u32 completion_live_count(void);

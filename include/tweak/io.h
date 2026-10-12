#pragma once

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

#define FILE_CAP 16
#define FILE_MAX_BYTES (1ULL << 20) /* 1 MiB per RAM file */
#define COMPLETION_CAP 16
#define COMPLETION_Q 32

typedef struct KFile {
    KObject obj;
    u8 *data;
    u64 size;
    u64 cap;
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
void file_info(const KFile *f, u64 *size, u64 *cap);
u32 file_live_count(void);

/* Completion queues. */
KCompletion *completion_create(int *err);
/* Posts a record; -1 when the ring is full (the object is signaled on success). */
int completion_post(KCompletion *c, u64 key, i64 status, u64 info);
/* Dequeues the oldest record into *out; -1 when empty. */
int completion_dequeue(KCompletion *c, IoCompletion *out);
u32 completion_live_count(void);

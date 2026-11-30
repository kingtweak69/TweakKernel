#pragma once

#include "tweak/kobject.h"

/* Pipes (M8): a bounded byte stream with two waitable ends. The read end
 * is signaled while data is buffered or no writer is left (EOF); the write
 * end while space is free or no reader is left. Reads and writes never
 * block: an empty pipe returns AGAIN (or 0 at EOF) and a full one AGAIN, and
 * the caller waits on the end and retries. Closing the last handle to an
 * end wakes the other side.
 *
 * Concurrency: UP, non-preemptible. SMP needs a per-pipe lock across the
 * ring and both end counts (LOCK_DISPATCH ordering, like completions). */

#define PIPE_CAP 128 /* 0.20.2: shells and Node.js child processes (was 32) */

typedef struct KPipe KPipe;

typedef struct {
    KObject obj;
    KPipe *pipe;
    u8 write;  /* 0 read end, 1 write end */
} KPipeEnd;

struct KPipe {
    KPipeEnd end[2];
    u8 *buf;
    u32 head;
    u32 count;
    u32 cap;
    u8 open[2]; /* end[i] still referenced */
    u8 used;
};

/* Creates a pipe; *rd and *wr each hold one reference. */
int pipe_create(KPipeEnd **rd, KPipeEnd **wr);
/* Returns bytes moved, 0 for EOF (read), -TWEAK_ERR_AGAIN, or -TWEAK_ERR_STATE
 * (write with no reader). Copies through the user-copy routines. */
i64 pipe_read(KPipeEnd *e, u64 cr3, u64 user, u64 len);
i64 pipe_write(KPipeEnd *e, u64 cr3, u64 user, u64 len);
u32 pipe_live_count(void);

#pragma once

#include "tweak/types.h"

/* Block devices (M7). A device reads 512-byte logical sectors into any
 * kernel buffer; DMA and bouncing are the driver's business. M9: a device
 * may also write (write is 0 on read-only devices) and flush its volatile
 * cache; TweakFS orders its commits with flush.
 *
 * Concurrency: UP, non-preemptible. Drivers poll for completion inside the
 * caller's syscall. SMP needs a per-device lock (or per-CPU queues). */

#define BLK_SECTOR 512u
#define BLK_MAX_DEVICES 4u

typedef struct BlockDev {
    char name[16];
    u64 sectors;
    int (*read)(struct BlockDev *dev, u64 lba, u32 count, void *buf);
    int (*write)(struct BlockDev *dev, u64 lba, u32 count, const void *buf);
    int (*flush)(struct BlockDev *dev);
    void *priv;
} BlockDev;

int blk_register(BlockDev *dev);
u32 blk_count(void);
BlockDev *blk_get(u32 index);

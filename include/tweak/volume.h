#pragma once

#include "tweak/blk.h"
#include "tweak/fat.h"
#include "tweak/part.h"
#include "tweak/tfs.h"

/* Mounted volumes (M7): every FAT or TweakFS partition found on every block
 * device, numbered in discovery order from 0. FAT is read-only; TweakFS
 * (M9) is writable when the device is. Path policy (drive letters,
 * prefixes) belongs to user space; the kernel resolves a path relative to
 * one volume's root.
 *
 * Concurrency: UP, non-preemptible; the volume table is written only at
 * boot. SMP needs the per-volume FAT lock described in fat.h. */

#define VOLUME_MAX 8u

#define VOL_FAT 1u
#define VOL_TFS 2u

typedef struct {
    BlockDev *dev;
    u32 dev_index;
    u32 kind;   /* VOL_FAT or VOL_TFS */
    PartInfo part;
    FatVol fat;
    TfsVol *tfs; /* heap: the transaction state is large */
} Volume;

/* Scans one device and mounts each FAT partition. Returns volumes added. */
u32 volume_scan(BlockDev *dev, u32 dev_index);
u32 volume_count(void);
Volume *volume_get(u32 index);
/* Maps FAT_E_* to -TWEAK_ERR_*. */
int volume_errno(int fat_err);
/* Maps TFS_E_* to -TWEAK_ERR_*. */
int volume_tfs_errno(int tfs_err);
int volume_writable(const Volume *v);
/* 0.21 batched TweakFS writes: up to VOLUME_BATCH_BLOCKS changed blocks wait
 * for one commit. volume_flush_tick commits them (from the scheduler loop);
 * volume_sync_all at once (before a reboot). */
#define VOLUME_BATCH_BLOCKS 2048u
#define VOLUME_FLUSH_IDLE_TICKS 50u  /* 0.5 s at 100 Hz */
#define VOLUME_FLUSH_BUSY_TICKS 300u /* 3 s */
void volume_flush_tick(int idle);
void volume_sync_all(void);

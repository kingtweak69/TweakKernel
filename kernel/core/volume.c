#include "tweak/volume.h"
#include "tweak/timer.h"

#include "tweak/clock.h"
#include "tweak/console.h"
#include "tweak/heap.h"
#include "tweak/string.h"
#include "tweak/syscall.h"

static BlockDev *g_blk[BLK_MAX_DEVICES];
static u32 g_nblk;
static Volume g_vol[VOLUME_MAX];
static u32 g_nvol;

int blk_register(BlockDev *dev) {
    if (g_nblk >= BLK_MAX_DEVICES) {
        return -1;
    }
    g_blk[g_nblk++] = dev;
    return 0;
}

u32 blk_count(void) {
    return g_nblk;
}

BlockDev *blk_get(u32 index) {
    return index < g_nblk ? g_blk[index] : 0;
}

static int dev_read(void *ctx, u64 lba, u32 count, void *buf) {
    BlockDev *d = ctx;
    return d->read(d, lba, count, buf);
}

static int dev_write(void *ctx, u64 lba, u32 count, const void *buf) {
    BlockDev *d = ctx;
    return d->write ? d->write(d, lba, count, buf) : -1;
}

static int dev_flush(void *ctx) {
    BlockDev *d = ctx;
    return d->flush ? d->flush(d) : 0;
}

/* GPT type of a TweakFS partition, on-disk byte order. */
static const u8 k_tfs_type[16] = {0x46, 0x4B, 0x57, 0x54, 0x31, 0x53, 0x53, 0x4F,
                                  0x80, 0x00, 0x54, 0x57, 0x4B, 0x4F, 0x53, 0x31};

static int mount_tfs(Volume *v, BlockDev *dev, const PartInfo *p) {
    TfsVol *t = kmalloc(sizeof(TfsVol));
    if (!t) {
        return TFS_E_NOMEM;
    }
    TfsDev td = {dev, dev_read, dev->write ? dev_write : 0, dev_flush, clock_now};
    int rc = tfs_mount(t, &td, p->lba, p->sectors, dev->write != 0);
    if (rc) {
        kfree(t);
        return rc;
    }
    v->tfs = t;
    v->kind = VOL_TFS;
    /* 0.21: writes are batched into one commit (volume_flush_tick). */
    tfs_batch(t, VOLUME_BATCH_BLOCKS);
    return 0;
}

u32 volume_scan(BlockDev *dev, u32 dev_index) {
    PartInfo parts[PART_MAX];
    int n = part_scan(dev_read, dev, dev->sectors, parts, PART_MAX);
    if (n < 0) {
        klog("vol: %s partition table unreadable\n", dev->name);
        return 0;
    }
    u32 added = 0;
    for (int i = 0; i < n && g_nvol < VOLUME_MAX; i++) {
        Volume *v = &g_vol[g_nvol];
        tweak_memset(v, 0, sizeof(*v));
        v->dev = dev;
        v->dev_index = dev_index;
        v->part = parts[i];
        int is_tfs = parts[i].scheme == PART_GPT && tweak_memcmp(parts[i].type, k_tfs_type, 16) == 0;
        /* An image written onto a bigger disk (a VPS): the TweakFS root, as
         * the last partition, grows to fill it. */
        u64 grown_sectors = 0;
        if (is_tfs && dev->write) {
            int g = part_gpt_grow(dev_read, dev_write, dev_flush, dev, dev->sectors, parts[i].index, &grown_sectors);
            if (g == 1) {
                klog("vol: %s part %u grown to %u MiB (the disk is bigger than the image)\n", dev->name,
                     parts[i].index, (unsigned)(grown_sectors / 2048));
                v->part.sectors = parts[i].sectors = grown_sectors;
            } else if (g < 0) {
                klog("vol: %s partition table not grown\n", dev->name);
            }
        }
        int rc = is_tfs ? mount_tfs(v, dev, &parts[i]) : fat_mount(&v->fat, dev_read, dev, parts[i].lba, parts[i].sectors);
        if (rc == 0 && is_tfs && v->tfs->writable && v->tfs->blocks < parts[i].sectors / TFS_SECTORS_PER_BLOCK) {
            u64 old_blocks = 0;
            int g = tfs_grow(v->tfs, parts[i].sectors, &old_blocks);
            klog("vol: %s part %u tweakfs grown from %u to %u MiB: %s\n", dev->name, parts[i].index,
                 (unsigned)(old_blocks / 256), (unsigned)(v->tfs->blocks / 256), g ? tfs_strerror(g) : "done");
        }
        if (rc != 0) {
            klog("vol: %s part %u not mountable (%s %d)\n", dev->name, parts[i].index, is_tfs ? "tweakfs" : "fat", rc);
            continue;
        }
        if (is_tfs) {
            klog("vol: %u %s part %u tweakfs label=%s blocks=%u generation=%u %s snapshots=%u\n", g_nvol, dev->name,
                 parts[i].index, v->tfs->sb.label, (unsigned)v->tfs->blocks, (unsigned)v->tfs->sb.generation,
                 v->tfs->writable ? "rw" : "ro", (unsigned)v->tfs->sb.snap_count);
            if (v->tfs->boot_trial_left >= 0) {
                klog("vol: %u trial boot, fallback snapshot %u, %u more boots before it falls back\n", g_nvol,
                     (unsigned)v->tfs->sb.trial_snap, (unsigned)v->tfs->boot_trial_left);
            }
            if (v->tfs->boot_rollback) {
                klog("vol: %u %s rollback to snapshot %u: %s\n", g_nvol,
                     v->tfs->boot_trial_failed ? "unconfirmed trial," : "scheduled", (unsigned)v->tfs->boot_rollback,
                     v->tfs->boot_rollback_rc ? tfs_strerror(v->tfs->boot_rollback_rc) : "done");
            }
        } else {
            v->kind = VOL_FAT;
            klog("vol: %u %s part %u fat%u label=%s sectors=%u cluster=%u\n", g_nvol, dev->name, parts[i].index,
                 v->fat.type, v->fat.label, (unsigned)v->fat.sectors, (unsigned)(v->fat.spc * FAT_SECTOR));
        }
        g_nvol++;
        added++;
    }
    return added;
}

u32 volume_count(void) {
    return g_nvol;
}

Volume *volume_get(u32 index) {
    return index < g_nvol ? &g_vol[index] : 0;
}

int volume_writable(const Volume *v) {
    return v->kind == VOL_TFS && v->tfs->writable;
}

int volume_tfs_errno(int e) {
    switch (e) {
    case TFS_E_NOENT:
        return -TWEAK_ERR_NOENT;
    case TFS_E_PATH:
    case TFS_E_ISDIR:
    case TFS_E_NOTDIR:
        return -TWEAK_ERR_INVAL;
    case TFS_E_EXIST:
        return -TWEAK_ERR_EXIST;
    case TFS_E_NOSPC:
        return -TWEAK_ERR_NOSPC;
    case TFS_E_NOTEMPTY:
        return -TWEAK_ERR_NOTEMPTY;
    case TFS_E_ROFS:
        return -TWEAK_ERR_PERM;
    case TFS_E_NOMEM:
        return -TWEAK_ERR_NOMEM;
    case TFS_E_BUSY:
        return -TWEAK_ERR_STATE;
    default:
        return -TWEAK_ERR_IO; /* I/O, corruption, not TweakFS */
    }
}

int volume_errno(int fat_err) {
    switch (fat_err) {
    case FAT_E_NOENT:
        return -TWEAK_ERR_NOENT;
    case FAT_E_PATH:
        return -TWEAK_ERR_INVAL;
    default:
        return -TWEAK_ERR_IO; /* device error or a corrupt volume */
    }
}

/* 0.21: commits batched TweakFS writes. Called from the scheduler loop on
 * every pass (idle 0) and before it halts with nothing to run (idle 1):
 * writes are on the disk half a second after the system goes quiet, and
 * at most three seconds after the first one even while it stays busy. */
void volume_flush_tick(int idle) {
    static u64 first[VOLUME_MAX];
    u64 now = timer_ticks();
    for (u32 i = 0; i < g_nvol; i++) {
        TfsVol *t = g_vol[i].kind == VOL_TFS ? g_vol[i].tfs : 0;
        if (!t || !t->pending) {
            first[i] = 0;
            continue;
        }
        if (!first[i]) {
            first[i] = now ? now : 1;
        }
        if (now - first[i] >= (idle ? VOLUME_FLUSH_IDLE_TICKS : VOLUME_FLUSH_BUSY_TICKS)) {
            int rc = tfs_sync(t);
            if (rc) {
                klog("vol: %u: writing batched changes failed: %s\n", (unsigned)i, tfs_strerror(rc));
            }
            first[i] = 0;
        }
    }
}

void volume_sync_all(void) {
    for (u32 i = 0; i < g_nvol; i++) {
        if (g_vol[i].kind == VOL_TFS && g_vol[i].tfs) {
            tfs_sync(g_vol[i].tfs);
        }
    }
}

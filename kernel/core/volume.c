#include "tweak/volume.h"

#include "tweak/console.h"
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
        int rc = fat_mount(&v->fat, dev_read, dev, parts[i].lba, parts[i].sectors);
        if (rc != FAT_OK) {
            klog("vol: %s part %u not FAT (%d)\n", dev->name, parts[i].index, rc);
            continue;
        }
        v->dev = dev;
        v->dev_index = dev_index;
        v->part = parts[i];
        klog("vol: %u %s part %u fat%u label=%s sectors=%u cluster=%u\n", g_nvol, dev->name, parts[i].index,
             v->fat.type, v->fat.label, (unsigned)v->fat.sectors, (unsigned)(v->fat.spc * FAT_SECTOR));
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

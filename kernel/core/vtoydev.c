#include "tweak/arch.h"
#include "tweak/blk.h"
#include "tweak/layout.h"
#include "tweak/console.h"
#include "tweak/heap.h"
#include "tweak/string.h"
#include "tweak/ventoy.h"
#include "tweak/vmm.h"

/* The disk image Ventoy booted, as a block device ("vtoy0"): sector n of the
 * image is wherever Ventoy's region list says it lies on the Ventoy disk.
 * Reads and writes go straight to those sectors, so the file on Ventoy's
 * exFAT/NTFS partition changes in place (its size and place never do). */

typedef struct {
    BlockDev dev;
    BlockDev *disk;
    TweakVentoy v;
    VtoyRegion *regions;
} VtoyDisk;

static VtoyDisk g_vd;

/* The longest run of image sectors from `lba` that is contiguous on disk;
 * *disk_lba gets where it starts. 0 when `lba` is not covered. */
static u32 run_at(const VtoyDisk *d, u64 lba, u32 count, u64 *disk_lba) {
    u64 at = vtoy_disk_sector(&d->v, d->regions, lba * BLK_SECTOR);
    if (at == ~0ull) {
        return 0;
    }
    *disk_lba = at;
    u32 n = 1;
    while (n < count && vtoy_disk_sector(&d->v, d->regions, (lba + n) * BLK_SECTOR) == at + n) {
        n++;
    }
    return n;
}

static int vd_io(BlockDev *b, u64 lba, u32 count, void *buf, int write) {
    VtoyDisk *d = b->priv;
    u8 *p = buf;
    if (lba + count > b->sectors) {
        return -1;
    }
    while (count) {
        u64 at = 0;
        u32 n = run_at(d, lba, count, &at);
        if (n == 0) {
            return -1;
        }
        int rc = write ? d->disk->write(d->disk, at, n, p) : d->disk->read(d->disk, at, n, p);
        if (rc != 0) {
            return rc;
        }
        lba += n;
        count -= n;
        p += (u64)n * BLK_SECTOR;
    }
    return 0;
}

static int vd_read(BlockDev *b, u64 lba, u32 count, void *buf) {
    return vd_io(b, lba, count, buf, 0);
}

static int vd_write(BlockDev *b, u64 lba, u32 count, const void *buf) {
    VtoyDisk *d = b->priv;
    if (!d->disk->write) {
        return -1;
    }
    return vd_io(b, lba, count, (void *)buf, 1);
}

static int vd_flush(BlockDev *b) {
    VtoyDisk *d = b->priv;
    return d->disk->flush ? d->disk->flush(d->disk) : 0;
}

/* ---- memdisk mode: the image's copy in memory ---- */
static BlockDev g_ram;
static u8 *g_ram_base;

static int ram_read(BlockDev *b, u64 lba, u32 count, void *buf) {
    if (lba + count > b->sectors) {
        return -1;
    }
    tweak_memcpy(buf, g_ram_base + lba * BLK_SECTOR, (u64)count * BLK_SECTOR);
    return 0;
}

static int ram_write(BlockDev *b, u64 lba, u32 count, const void *buf) {
    if (lba + count > b->sectors) {
        return -1;
    }
    tweak_memcpy(g_ram_base + lba * BLK_SECTOR, buf, (u64)count * BLK_SECTOR);
    return 0;
}

static int ram_flush(BlockDev *b) {
    (void)b;
    return 0;
}

static int attach_ram(const TweakVentoy *v) {
    u64 bytes = (v->ram_size + TWEAK_PAGE_SIZE - 1) & ~(TWEAK_PAGE_SIZE - 1);
    if (bytes > TWEAK_RAMDISK_SIZE) {
        klog("ventoy: memdisk image too large (%u MiB)\n", (unsigned)(v->ram_size >> 20));
        return -1;
    }
    for (u64 off = 0; off < bytes; off += TWEAK_PAGE_SIZE) {
        if (arch_map4k(TWEAK_RAMDISK_BASE + off, v->ram_phys + off, TWEAK_VMM_WRITE | TWEAK_VMM_NX) != 0) {
            klog("ventoy: memdisk image could not be mapped\n");
            return -1;
        }
    }
    g_ram_base = (u8 *)(uptr)TWEAK_RAMDISK_BASE;
    tweak_memset(&g_ram, 0, sizeof(g_ram));
    tweak_strcpy(g_ram.name, "vtoyram", sizeof(g_ram.name));
    g_ram.sectors = v->ram_size / BLK_SECTOR;
    g_ram.read = ram_read;
    g_ram.write = ram_write;
    g_ram.flush = ram_flush;
    if (blk_register(&g_ram) != 0) {
        return -1;
    }
    klog("ventoy: memdisk mode, the image is a copy in memory (%u MiB): changes are lost at power-off\n",
         (unsigned)(v->ram_size >> 20));
    return 1;
}

/* Finds the Ventoy disk among the registered block devices (its GUID at
 * offset 0x180 of sector 0) and registers the image on it. 1 attached,
 * 0 not booted by Ventoy, -1 not found. */
int ventoy_attach(const TweakVentoy *v) {
    if (v && v->present == VTOY_MODE_RAM) {
        return attach_ram(v);
    }
    if (!v || v->present != VTOY_MODE_DISK || v->region_count == 0 || v->region_count > VTOY_MAX_REGIONS) {
        return 0;
    }
    static u8 sector[BLK_SECTOR];
    BlockDev *found = 0;
    u32 ndev = blk_count();
    for (u32 i = 0; i < ndev && !found; i++) {
        BlockDev *b = blk_get(i);
        if (b->read(b, 0, 1, sector) != 0) {
            continue;
        }
        int same = 1;
        for (u32 k = 0; k < 16; k++) {
            same &= sector[VTOY_DISK_GUID_OFFSET + k] == v->disk_guid[k];
        }
        if (same) {
            found = b;
        }
    }
    if (!found) {
        klog("ventoy: booted from %s, but its disk was not found\n", v->image_path);
        return -1;
    }
    u64 bytes = (u64)v->region_count * sizeof(VtoyRegion);
    VtoyRegion *copy = kmalloc(bytes);
    if (!copy) {
        return -1;
    }
    tweak_memcpy(copy, (const void *)(uptr)vmm_hhdm(v->regions_phys), bytes);
    tweak_memset(&g_vd, 0, sizeof(g_vd));
    g_vd.disk = found;
    g_vd.v = *v;
    g_vd.regions = copy;
    tweak_strcpy(g_vd.dev.name, "vtoy0", sizeof(g_vd.dev.name));
    g_vd.dev.sectors = v->image_size / BLK_SECTOR;
    g_vd.dev.read = vd_read;
    g_vd.dev.write = found->write ? vd_write : 0;
    g_vd.dev.flush = vd_flush;
    g_vd.dev.priv = &g_vd;
    if (blk_register(&g_vd.dev) != 0) {
        kfree(copy);
        return -1;
    }
    klog("ventoy: %s on %s as vtoy0, %u MiB in %u regions\n", v->image_path, found->name,
         (unsigned)(v->image_size >> 20), v->region_count);
    return 1;
}

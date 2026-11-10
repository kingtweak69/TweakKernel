#include "tweak/pcidev.h"

#include "tweak/arch.h"
#include "tweak/kproc.h"
#include "tweak/pmm.h"
#include "tweak/string.h"
#include "tweak/syscall.h"
#include "tweak/vm.h"

typedef struct {
    u8 bus, dev, fn, claimable;
    u16 vendor, device, sub_vendor, sub_device;
    u8 class_code, subclass, prog_if, revision;
    u16 boot_command; /* as the firmware left it */
    u64 owner;        /* pid, 0 = nobody */
    u64 bar_base[6], bar_size[6];
} Dev;

static Dev g_dev[PCIDEV_MAX];
static u32 g_count;
static const PciOps *g_ops;

void pcidev_set_ops(const PciOps *ops) {
    g_ops = ops;
}

void pcidev_reset(void) {
    tweak_memset(g_dev, 0, sizeof(g_dev));
    g_count = 0;
}

u32 pcidev_count(void) {
    return g_count;
}

static u32 rd(const Dev *d, u8 off) {
    return g_ops->read(d->bus, d->dev, d->fn, off);
}

static void wr(const Dev *d, u8 off, u32 v) {
    g_ops->write(d->bus, d->dev, d->fn, off, v);
}

/* Sizes the memory BARs: decoding off, all ones written, the mask read
 * back, the BAR and the command register restored. */
static void size_bars(Dev *d) {
    const u32 cmd = rd(d, 0x04) & 0xFFFF;
    wr(d, 0x04, cmd & ~(TWEAK_PCI_CMD_MEMORY | 0x1u));
    for (u32 bar = 0; bar < 6; bar++) {
        const u8 off = (u8)(0x10 + bar * 4);
        const u32 lo = rd(d, off);
        if (lo & 1) {
            continue; /* I/O */
        }
        const int is64 = ((lo >> 1) & 3) == 2 && bar < 5;
        const u32 hi = is64 ? rd(d, (u8)(off + 4)) : 0;
        wr(d, off, 0xFFFFFFFFu);
        const u32 m32 = rd(d, off) & ~0xFu;
        u64 mask;
        if (is64) {
            wr(d, (u8)(off + 4), 0xFFFFFFFFu);
            mask = ((u64)rd(d, (u8)(off + 4)) << 32) | m32;
            wr(d, (u8)(off + 4), hi);
        } else {
            mask = m32 ? (0xFFFFFFFF00000000ull | m32) : 0; /* 0: not implemented */
        }
        wr(d, off, lo);
        const u64 base = (lo & ~0xFull) | ((u64)hi << 32);
        if (mask) {
            const u64 size = ~mask + 1;
            if (base && size >= 16 && (size & (size - 1)) == 0) {
                d->bar_base[bar] = base;
                d->bar_size[bar] = size;
            }
        }
        if (is64) {
            bar++;
        }
    }
    wr(d, 0x04, cmd);
}

int pcidev_add(u8 bus, u8 dev, u8 fn, int claimable) {
    if (!g_ops || g_count >= PCIDEV_MAX) {
        return -1;
    }
    Dev *d = &g_dev[g_count];
    tweak_memset(d, 0, sizeof(*d));
    d->bus = bus;
    d->dev = dev;
    d->fn = fn;
    const u32 id = rd(d, 0x00);
    if ((id & 0xFFFF) == 0xFFFF) {
        return -1;
    }
    const u32 cls = rd(d, 0x08), sub = rd(d, 0x2C);
    d->vendor = (u16)id;
    d->device = (u16)(id >> 16);
    d->revision = (u8)cls;
    d->prog_if = (u8)(cls >> 8);
    d->subclass = (u8)(cls >> 16);
    d->class_code = (u8)(cls >> 24);
    d->sub_vendor = (u16)sub;
    d->sub_device = (u16)(sub >> 16);
    d->claimable = (u8)(claimable != 0);
    d->boot_command = (u16)(rd(d, 0x04) & 0xFFFF);
    if (d->claimable) {
        size_bars(d); /* the screen's GPU is never touched */
    }
    return (int)g_count++;
}

static Dev *get(u32 index) {
    return index < g_count ? &g_dev[index] : 0;
}

int pcidev_info(const Process *p, u32 index, TweakPciDevice *out) {
    const Dev *d = get(index);
    if (!d) {
        return -TWEAK_ERR_NOENT;
    }
    tweak_memset(out, 0, sizeof(*out));
    out->size = sizeof(*out);
    out->version = 1;
    out->bus = d->bus;
    out->dev = d->dev;
    out->fn = d->fn;
    out->flags = (u8)((d->claimable ? TWEAK_PCIDEV_CLAIMABLE : 0) | (d->owner ? TWEAK_PCIDEV_CLAIMED : 0) |
                      (d->owner && p && d->owner == p->pid ? TWEAK_PCIDEV_MINE : 0));
    out->vendor = d->vendor;
    out->device = d->device;
    out->class_code = d->class_code;
    out->subclass = d->subclass;
    out->prog_if = d->prog_if;
    out->revision = d->revision;
    out->subsystem_vendor = d->sub_vendor;
    out->subsystem_device = d->sub_device;
    out->command = (u16)(rd(d, 0x04) & 0xFFFF);
    for (int i = 0; i < 6; i++) {
        out->bar_base[i] = d->bar_base[i];
        out->bar_size[i] = d->bar_size[i];
    }
    return 0;
}

static Dev *owned(const Process *p, u32 index, int *err) {
    Dev *d = get(index);
    if (!d) {
        *err = -TWEAK_ERR_NOENT;
        return 0;
    }
    if (d->owner != p->pid) {
        *err = -TWEAK_ERR_PERM;
        return 0;
    }
    return d;
}

int pcidev_claim(Process *p, u32 index) {
    Dev *d = get(index);
    if (!d) {
        return -TWEAK_ERR_NOENT;
    }
    if (!d->claimable) {
        return -TWEAK_ERR_PERM;
    }
    if (d->owner == p->pid) {
        return 0;
    }
    if (d->owner) {
        return -TWEAK_ERR_STATE;
    }
    d->owner = p->pid;
    return 0;
}

int pcidev_command(Process *p, u32 index, u32 bits, u32 *out) {
    int err = 0;
    Dev *d = owned(p, index, &err);
    if (!d) {
        return err;
    }
    const u32 allowed = TWEAK_PCI_CMD_MEMORY | TWEAK_PCI_CMD_MASTER;
    if (bits & ~allowed) {
        return -TWEAK_ERR_INVAL;
    }
    const u32 cmd = rd(d, 0x04) & 0xFFFF;
    wr(d, 0x04, (cmd & ~allowed) | bits);
    *out = rd(d, 0x04) & 0xFFFF;
    return 0;
}

int pcidev_config_read(const Process *p, u32 index, u32 offset, u32 *out) {
    int err = 0;
    Dev *d = owned(p, index, &err);
    if (!d) {
        return err;
    }
    if ((offset & 3) || offset >= 256) {
        return -TWEAK_ERR_INVAL;
    }
    *out = rd(d, (u8)offset);
    return 0;
}

int pcidev_map_bar(Process *p, u32 index, u32 bar, u64 offset, u64 size, u64 *out) {
    int err = 0;
    Dev *d = owned(p, index, &err);
    if (!d) {
        return err;
    }
    if (bar > 5 || !d->bar_size[bar]) {
        return -TWEAK_ERR_NOENT;
    }
    if ((offset & 0xFFF) || size == 0 || (size & 0xFFF) || offset >= d->bar_size[bar] ||
        size > d->bar_size[bar] - offset) {
        return -TWEAK_ERR_INVAL;
    }
    return vm_map_mmio(&p->vm, d->bar_base[bar] + offset, size, out);
}

void pcidev_release(Process *p) {
    if (!p) {
        return;
    }
    for (u32 i = 0; i < g_count; i++) {
        if (g_dev[i].owner && g_dev[i].owner == p->pid) {
            /* Back as the firmware left it: no decoding or bus mastering the
             * firmware did not turn on. (Its mappings go with its VM.) */
            wr(&g_dev[i], 0x04, g_dev[i].boot_command);
            g_dev[i].owner = 0;
        }
    }
}

/* ------------------------------------------------------------------ DMA */

typedef struct {
    u64 pid; /* 0 = free record */
    u64 va, pages;
    u32 nchunks;
    u64 chunk[PCIDEV_DMA_CHUNKS]; /* physical base of each chunk */
    u64 chunk_pages[PCIDEV_DMA_CHUNKS];
} Dma;

static Dma g_dma[PCIDEV_DMA_MAX];

static int owns_device(const Process *p) {
    for (u32 i = 0; i < g_count; i++) {
        if (g_dev[i].owner && g_dev[i].owner == p->pid) {
            return 1;
        }
    }
    return 0;
}

static u64 dma_total(const Process *p) {
    u64 t = 0;
    for (int i = 0; i < PCIDEV_DMA_MAX; i++) {
        if (g_dma[i].pid == p->pid) {
            t += g_dma[i].pages * TWEAK_PAGE_SIZE;
        }
    }
    return t;
}

static void dma_free_frames(Dma *d) {
    for (u32 c = 0; c < d->nchunks; c++) {
        for (u64 k = 0; k < d->chunk_pages[c]; k++) {
            pmm_free(d->chunk[c] + k * TWEAK_PAGE_SIZE);
        }
    }
    tweak_memset(d, 0, sizeof(*d));
}

int pcidev_dma_alloc(Process *p, u64 size, u32 flags, u64 *va) {
    if (!owns_device(p)) {
        return -TWEAK_ERR_PERM;
    }
    if (size == 0 || (size & (TWEAK_PAGE_SIZE - 1)) || (flags & ~TWEAK_DMA_CONTIGUOUS)) {
        return -TWEAK_ERR_INVAL;
    }
    const int contiguous = (flags & TWEAK_DMA_CONTIGUOUS) != 0;
    if (size > PCIDEV_DMA_LIMIT || (contiguous && size > (64ull << 20)) ||
        (!contiguous && size > PCIDEV_DMA_CHUNK * PCIDEV_DMA_CHUNKS) || dma_total(p) + size > PCIDEV_DMA_LIMIT) {
        return -TWEAK_ERR_NOMEM;
    }
    Dma *d = 0;
    for (int i = 0; i < PCIDEV_DMA_MAX && !d; i++) {
        if (!g_dma[i].pid) {
            d = &g_dma[i];
        }
    }
    if (!d) {
        return -TWEAK_ERR_NOMEM;
    }
    tweak_memset(d, 0, sizeof(*d));
    const u64 pages = size / TWEAK_PAGE_SIZE;
    const u64 per = contiguous ? pages : PCIDEV_DMA_CHUNK / TWEAK_PAGE_SIZE;
    for (u64 done = 0; done < pages;) {
        const u64 n = pages - done < per ? pages - done : per;
        const u64 base = pmm_alloc_contig(n);
        if (!base) {
            dma_free_frames(d);
            return -TWEAK_ERR_NOMEM;
        }
        for (u64 k = 0; k < n; k++) {
            tweak_memset(arch_page_pointer(base + k * TWEAK_PAGE_SIZE, 1), 0, TWEAK_PAGE_SIZE);
        }
        d->chunk[d->nchunks] = base;
        d->chunk_pages[d->nchunks] = n;
        d->nchunks++;
        done += n;
    }
    /* One device-kind region per chunk would use up the VM table; map the
     * chunks back to back into one region instead. */
    u64 at = 0;
    int rc = vm_map_frames(&p->vm, d->chunk, d->chunk_pages, d->nchunks, &at);
    if (rc) {
        dma_free_frames(d);
        return rc;
    }
    d->pid = p->pid;
    d->va = at;
    d->pages = pages;
    *va = at;
    return 0;
}

static const Dma *dma_find(const Process *p, u64 va) {
    for (int i = 0; i < PCIDEV_DMA_MAX; i++) {
        if (g_dma[i].pid && g_dma[i].pid == p->pid && g_dma[i].va == va) {
            return &g_dma[i];
        }
    }
    return 0;
}

u64 pcidev_dma_pages(const Process *p, u64 va) {
    const Dma *d = dma_find(p, va);
    return d ? d->pages : 0;
}

int pcidev_dma_phys(const Process *p, u64 va, u64 page, u64 *phys) {
    const Dma *d = dma_find(p, va);
    if (!d) {
        return -TWEAK_ERR_NOENT;
    }
    if (page >= d->pages) {
        return -TWEAK_ERR_INVAL;
    }
    for (u32 c = 0; c < d->nchunks; c++) {
        if (page < d->chunk_pages[c]) {
            *phys = d->chunk[c] + page * TWEAK_PAGE_SIZE;
            return 0;
        }
        page -= d->chunk_pages[c];
    }
    return -TWEAK_ERR_INVAL;
}

void pcidev_release_dma(Process *p) {
    if (!p) {
        return;
    }
    for (int i = 0; i < PCIDEV_DMA_MAX; i++) {
        if (g_dma[i].pid && g_dma[i].pid == p->pid) {
            dma_free_frames(&g_dma[i]);
        }
    }
}

#include "kernel/drivers/virtio.h"

#include "kernel/platform/pc/pci.h"
#include "tweak/arch.h"
#include "tweak/blk.h"
#include "tweak/console.h"
#include "tweak/input.h"
#include "tweak/layout.h"
#include "tweak/pmm.h"
#include "tweak/string.h"
#include "tweak/usbstor.h"

/* VirtIO disks (0.20.0), the way virtual machines and VPSes give theirs:
 * virtio-scsi (Contabo, many KVM hosts) and virtio-blk.
 *
 * Both PCI transports: modern (VirtIO 1.0, registers in memory BARs found
 * through vendor capabilities) and legacy (one I/O BAR, for older
 * hypervisors). One virtqueue per disk, polled like the NVMe driver: one
 * request in flight, interrupts off (INTx masked, the avail ring asks for
 * none). Data moves through a 64 KiB DMA bounce buffer.
 *
 * The device sees only frames this driver allocated for it; a completion
 * is trusted only when the used ring names the request's first descriptor
 * and, for SCSI, the response and status are good. */

#define VENDOR 0x1AF4
#define ST_ACK 1u
#define ST_DRIVER 2u
#define ST_DRIVER_OK 4u
#define ST_FEATURES_OK 8u
#define ST_FAILED 128u

#define F_VERSION_1 32u
#define BLK_F_RO 5u
#define BLK_F_BLK_SIZE 6u
#define BLK_F_FLUSH 9u

#define BOUNCE_PAGES 16u /* 64 KiB: 128 sectors per request */
#define SPIN_LIMIT 400000000ull
#define MAX_DISKS 4
#define MAX_QSIZE 256u

typedef struct {
    u64 addr;
    u32 len;
    u16 flags, next;
} VqDesc;
#define DESC_NEXT 1u
#define DESC_WRITE 2u

typedef struct {
    u16 size;
    u16 last_used;
    u16 avail_idx;
    u16 notify_off;
    volatile VqDesc *desc;
    volatile u16 *avail; /* flags, idx, ring[size] */
    volatile u8 *used;   /* flags, idx, {u32 id, u32 len}[size] */
    u64 phys;
} Vq;

typedef struct {
    PciFunc f;
    int modern;
    /* modern */
    volatile u8 *common, *notify, *devcfg;
    u32 notify_mult;
    /* legacy */
    u16 io;
    Vq q;
    /* one page for request headers and replies, and the bounce buffer */
    u8 *cmd;
    u64 cmd_phys;
    u8 *bounce;
    u64 bounce_phys;
    /* the disk */
    int scsi;
    u8 target;
    u32 cdb_size, sense_size;
    int can_flush;
    BlockDev dev;
} Vdisk;

static Vdisk g_disk[MAX_DISKS];
static u32 g_ndisk;

/* ---- port I/O for the legacy transport ---- */
static u8 inb_(u16 p) {
    u8 v;
    __asm__ volatile("inb %1, %0" : "=a"(v) : "Nd"(p));
    return v;
}
static u16 inw_(u16 p) {
    u16 v;
    __asm__ volatile("inw %1, %0" : "=a"(v) : "Nd"(p));
    return v;
}
static void outb_(u16 p, u8 v) {
    __asm__ volatile("outb %0, %1" ::"a"(v), "Nd"(p));
}
static void outw_(u16 p, u16 v) {
    __asm__ volatile("outw %0, %1" ::"a"(v), "Nd"(p));
}

static u32 mr32(volatile u8 *b, u32 off) {
    return *(volatile u32 *)(b + off);
}
static void mw32(volatile u8 *b, u32 off, u32 v) {
    *(volatile u32 *)(b + off) = v;
}
static u16 mr16(volatile u8 *b, u32 off) {
    return *(volatile u16 *)(b + off);
}
static void mw16(volatile u8 *b, u32 off, u16 v) {
    *(volatile u16 *)(b + off) = v;
}
static void mw64(volatile u8 *b, u32 off, u64 v) {
    mw32(b, off, (u32)v);
    mw32(b, off + 4, (u32)(v >> 32));
}

/* Modern common configuration registers. */
#define C_DFSEL 0x00
#define C_DF 0x04
#define C_GFSEL 0x08
#define C_GF 0x0C
#define C_STATUS 0x14
#define C_QSEL 0x16
#define C_QSIZE 0x18
#define C_QMSIX 0x1A
#define C_QENABLE 0x1C
#define C_QNOTIFY 0x1E
#define C_QDESC 0x20
#define C_QDRIVER 0x28
#define C_QDEVICE 0x30

/* Legacy I/O registers. */
#define L_DF 0x00
#define L_GF 0x04
#define L_QPFN 0x08
#define L_QSIZE 0x0C
#define L_QSEL 0x0E
#define L_QNOTIFY 0x10
#define L_STATUS 0x12
#define L_CONFIG 0x14 /* without MSI-X */

static void set_status(Vdisk *d, u8 s) {
    if (d->modern) {
        *(volatile u8 *)(d->common + C_STATUS) = s;
    } else {
        outb_((u16)(d->io + L_STATUS), s);
    }
}
static u8 get_status(Vdisk *d) {
    return d->modern ? *(volatile u8 *)(d->common + C_STATUS) : inb_((u16)(d->io + L_STATUS));
}

static u32 cfg32(Vdisk *d, u32 off) {
    if (d->modern) {
        return mr32(d->devcfg, off);
    }
    u32 v = 0;
    for (int i = 3; i >= 0; i--) {
        v = (v << 8) | inb_((u16)(d->io + L_CONFIG + off + (u32)i));
    }
    return v;
}
static u64 cfg64(Vdisk *d, u32 off) {
    return (u64)cfg32(d, off) | ((u64)cfg32(d, off + 4) << 32);
}

static void *dma_pages(u32 n, u64 *phys) {
    *phys = n == 1 ? pmm_alloc() : pmm_alloc_contig(n);
    if (!*phys) {
        return 0;
    }
    void *p = arch_page_pointer(*phys, 1);
    tweak_memset(p, 0, (u64)n * TWEAK_PAGE_SIZE);
    return p;
}

/* ---- finding the modern registers ---- */
static int map_modern(Vdisk *d) {
    const PciFunc *f = &d->f;
    if ((pci_read32(f->bus, f->dev, f->fn, 0x04) >> 16 & 0x10) == 0) {
        return -1; /* no capability list */
    }
    struct {
        u8 bar;
        u32 off, len;
    } cap[5] = {{0, 0, 0}};
    int found[5] = {0};
    u32 mult = 0;
    u8 p = (u8)(pci_read32(f->bus, f->dev, f->fn, 0x34) & 0xFC);
    for (int guard = 0; p && guard < 48; guard++) {
        u32 h = pci_read32(f->bus, f->dev, f->fn, p);
        if ((h & 0xFF) == 0x09) {
            u8 type = (u8)(h >> 24);
            u8 bar = (u8)(pci_read32(f->bus, f->dev, f->fn, (u8)(p + 4)) & 0xFF);
            u32 off = pci_read32(f->bus, f->dev, f->fn, (u8)(p + 8));
            u32 len = pci_read32(f->bus, f->dev, f->fn, (u8)(p + 12));
            if (type >= 1 && type <= 4 && bar < 6 && !found[type]) {
                found[type] = 1;
                cap[type].bar = bar;
                cap[type].off = off;
                cap[type].len = len;
                if (type == 2) {
                    mult = pci_read32(f->bus, f->dev, f->fn, (u8)(p + 16));
                }
            }
        }
        p = (u8)((h >> 8) & 0xFC);
    }
    if (!found[1] || !found[2]) { /* common and notify are required */
        return -1;
    }
    /* Map each BAR once, far enough for every structure in it. */
    volatile u8 *base[6] = {0};
    for (int t = 1; t <= 4; t++) {
        if (!found[t] || base[cap[t].bar]) {
            continue;
        }
        u64 end = 0;
        for (int u = 1; u <= 4; u++) {
            if (found[u] && cap[u].bar == cap[t].bar && (u64)cap[u].off + cap[u].len > end) {
                end = (u64)cap[u].off + cap[u].len;
            }
        }
        u32 pages = (u32)((end + TWEAK_PAGE_SIZE - 1) / TWEAK_PAGE_SIZE);
        if (pages == 0 || pages > 64) {
            return -1;
        }
        base[cap[t].bar] = pci_map_bar(f, cap[t].bar, pages);
        if (!base[cap[t].bar]) {
            return -1;
        }
    }
    d->common = base[cap[1].bar] + cap[1].off;
    d->notify = base[cap[2].bar] + cap[2].off;
    d->notify_mult = mult;
    d->devcfg = found[4] ? base[cap[4].bar] + cap[4].off : 0;
    return d->devcfg ? 0 : -1;
}

/* ---- status, features, the queue ---- */
static int negotiate(Vdisk *d, u64 want) {
    set_status(d, 0);
    if (d->modern) {
        for (u32 i = 0; i < 1000000 && get_status(d) != 0; i++) {
        }
    }
    set_status(d, ST_ACK);
    set_status(d, ST_ACK | ST_DRIVER);
    u64 have;
    if (d->modern) {
        mw32(d->common, C_DFSEL, 0);
        have = mr32(d->common, C_DF);
        mw32(d->common, C_DFSEL, 1);
        have |= (u64)mr32(d->common, C_DF) << 32;
        u64 use = have & (want | (1ull << F_VERSION_1));
        if (!(use & (1ull << F_VERSION_1))) {
            return -1;
        }
        mw32(d->common, C_GFSEL, 0);
        mw32(d->common, C_GF, (u32)use);
        mw32(d->common, C_GFSEL, 1);
        mw32(d->common, C_GF, (u32)(use >> 32));
        set_status(d, ST_ACK | ST_DRIVER | ST_FEATURES_OK);
        if (!(get_status(d) & ST_FEATURES_OK)) {
            return -1;
        }
        d->can_flush = (int)((use >> BLK_F_FLUSH) & 1);
        return (int)((use >> BLK_F_RO) & 1) << 1; /* bit 1: read-only */
    }
    u32 l = 0;
    for (int i = 0; i < 4; i++) {
        l |= (u32)inb_((u16)(d->io + L_DF + (u32)i)) << (8 * i);
    }
    u32 use = l & (u32)want;
    __asm__ volatile("outl %0, %1" ::"a"(use), "Nd"((u16)(d->io + L_GF)));
    d->can_flush = (int)((use >> BLK_F_FLUSH) & 1);
    return (int)((use >> BLK_F_RO) & 1) << 1;
}

static int setup_queue(Vdisk *d, u16 index) {
    Vq *q = &d->q;
    u32 n;
    if (d->modern) {
        mw16(d->common, C_QSEL, index);
        n = mr16(d->common, C_QSIZE);
        if (n == 0) {
            return -1;
        }
        if (n > 64) {
            n = 64;
        }
        mw16(d->common, C_QSIZE, (u16)n);
    } else {
        outw_((u16)(d->io + L_QSEL), index);
        n = inw_((u16)(d->io + L_QSIZE));
        if (n == 0 || n > MAX_QSIZE || (n & (n - 1))) {
            return -1;
        }
    }
    /* The legacy layout (both transports): descriptors, avail ring, then
     * the used ring on the next 4 KiB boundary. */
    u64 used_off = ((u64)16 * n + 6 + 2 * n + 4095) & ~4095ull;
    u64 bytes = used_off + 6 + 8 * n;
    u32 pages = (u32)((bytes + 4095) / 4096);
    u8 *mem = dma_pages(pages, &q->phys);
    if (!mem) {
        return -1;
    }
    q->size = (u16)n;
    q->desc = (volatile VqDesc *)mem;
    q->avail = (volatile u16 *)(mem + 16 * n);
    q->used = mem + used_off;
    q->avail[0] = 1; /* VRING_AVAIL_F_NO_INTERRUPT */
    q->last_used = q->avail_idx = 0;
    if (d->modern) {
        mw16(d->common, C_QMSIX, 0xFFFF);
        mw64(d->common, C_QDESC, q->phys);
        mw64(d->common, C_QDRIVER, q->phys + 16 * n);
        mw64(d->common, C_QDEVICE, q->phys + used_off);
        q->notify_off = mr16(d->common, C_QNOTIFY);
        mw16(d->common, C_QENABLE, 1);
    } else {
        __asm__ volatile("outl %0, %1" ::"a"((u32)(q->phys >> 12)), "Nd"((u16)(d->io + L_QPFN)));
    }
    return 0;
}

typedef struct {
    u64 phys;
    u32 len;
    int device_writes;
} Seg;

/* Puts one chain on the queue, rings the doorbell and waits for it. */
static int run(Vdisk *d, u16 qindex, const Seg *seg, u32 n) {
    Vq *q = &d->q;
    if (n > q->size) {
        return -1;
    }
    for (u32 i = 0; i < n; i++) {
        q->desc[i].addr = seg[i].phys;
        q->desc[i].len = seg[i].len;
        q->desc[i].flags = (u16)((i + 1 < n ? DESC_NEXT : 0) | (seg[i].device_writes ? DESC_WRITE : 0));
        q->desc[i].next = (u16)(i + 1);
    }
    q->avail[2 + (q->avail_idx % q->size)] = 0; /* the chain starts at descriptor 0 */
    __asm__ volatile("mfence" ::: "memory");
    q->avail_idx++;
    q->avail[1] = q->avail_idx;
    __asm__ volatile("mfence" ::: "memory");
    if (d->modern) {
        mw16(d->notify, (u32)q->notify_off * d->notify_mult, qindex);
    } else {
        outw_((u16)(d->io + L_QNOTIFY), qindex);
    }
    volatile u16 *used_idx = (volatile u16 *)(q->used + 2);
    for (u64 spin = 0; spin < SPIN_LIMIT; spin++) {
        if (*used_idx != q->last_used) {
            __asm__ volatile("" ::: "memory");
            volatile u32 *elem = (volatile u32 *)(q->used + 4 + 8 * (q->last_used % q->size));
            u32 id = elem[0];
            q->last_used++;
            return id == 0 ? 0 : -1;
        }
        if ((spin & 4095) == 4095) {
            input_poll_in_wait(); /* keep keyboards drained (interrupts are off) */
        }
        __asm__ volatile("pause");
    }
    klog("virtio: %s request timed out\n", d->dev.name);
    return -1;
}

/* ---- virtio-scsi ---- */
#define SCSI_REQQ 2u

/* One SCSI command; data_phys/len is the data stage (in the bounce
 * buffer), `in` its direction. Returns the SCSI status (0 good), or -1. */
static int scsi_cmd(Vdisk *d, const u8 *cdb, u32 cdb_len, u32 len, int in, int *sense_key) {
    u8 *req = d->cmd;
    u32 req_len = 19 + d->cdb_size;
    u8 *resp = d->cmd + 512;
    u32 resp_len = 12 + d->sense_size;
    tweak_memset(req, 0, req_len);
    tweak_memset(resp, 0xFF, resp_len);
    req[0] = 1;
    req[1] = d->target;
    req[2] = 0x40; /* LUN 0, flat addressing */
    req[3] = 0;
    tweak_memcpy(req + 19, cdb, cdb_len);
    Seg seg[3];
    u32 n = 0;
    seg[n++] = (Seg){d->cmd_phys, req_len, 0};
    if (len && !in) {
        seg[n++] = (Seg){d->bounce_phys, len, 0};
    }
    seg[n++] = (Seg){d->cmd_phys + 512, resp_len, 1};
    if (len && in) {
        seg[n++] = (Seg){d->bounce_phys, len, 1};
    }
    if (run(d, SCSI_REQQ, seg, n) != 0) {
        return -1;
    }
    u8 response = resp[11], status = resp[10];
    if (response != 0) { /* VIRTIO_SCSI_S_OK */
        return -1;
    }
    if (sense_key) {
        u32 sl = (u32)resp[0] | ((u32)resp[1] << 8);
        *sense_key = status ? scsi_sense_key(resp + 12, sl < d->sense_size ? sl : d->sense_size) : 0;
    }
    return status;
}

static int scsi_rw_dev(Vdisk *d, int write, u64 lba, u32 count, u8 *buf) {
    while (count) {
        u32 n = count > BOUNCE_PAGES * 8 ? BOUNCE_PAGES * 8 : count;
        if (write) {
            tweak_memcpy(d->bounce, buf, (u64)n * 512);
        }
        u8 cdb[16];
        u8 len = scsi_rw(cdb, write, lba, n);
        int ok = -1;
        for (int attempt = 0; attempt < 3 && ok != 0; attempt++) {
            ok = scsi_cmd(d, cdb, len, n * 512, !write, 0);
        }
        if (ok != 0) {
            return -1;
        }
        if (!write) {
            tweak_memcpy(buf, d->bounce, (u64)n * 512);
        }
        lba += n;
        count -= n;
        buf += (u64)n * 512;
    }
    return 0;
}

static int scsi_read(BlockDev *dev, u64 lba, u32 count, void *buf) {
    return scsi_rw_dev(dev->priv, 0, lba, count, buf);
}
static int scsi_write(BlockDev *dev, u64 lba, u32 count, const void *buf) {
    return scsi_rw_dev(dev->priv, 1, lba, count, (u8 *)buf);
}
static int scsi_flush(BlockDev *dev) {
    u8 cdb[16];
    u8 len = scsi_sync_cache(cdb);
    return scsi_cmd(dev->priv, cdb, len, 0, 0, 0) == 0 ? 0 : -1;
}

/* A disk at `target`, LUN 0: INQUIRY says direct access, READ CAPACITY
 * says 512-byte blocks. */
static int scsi_probe_target(Vdisk *d, u8 target, u64 *blocks) {
    d->target = target;
    u8 cdb[16];
    u8 len = scsi_inquiry(cdb, 36);
    int sk = 0;
    if (scsi_cmd(d, cdb, len, 36, 1, &sk) != 0) {
        return -1;
    }
    if ((d->bounce[0] & 0x1F) != 0 || (d->bounce[0] >> 5) != 0) {
        return -1; /* not a disk (a CD-ROM, or nothing) */
    }
    for (int attempt = 0; attempt < 4; attempt++) { /* unit attention after reset */
        len = scsi_test_unit_ready(cdb);
        if (scsi_cmd(d, cdb, len, 0, 0, &sk) == 0) {
            break;
        }
    }
    u32 bs = 0;
    len = scsi_read_capacity10(cdb);
    if (scsi_cmd(d, cdb, len, 8, 1, &sk) != 0) {
        return -1;
    }
    int r = scsi_capacity10(d->bounce, 8, blocks, &bs);
    if (r == 1) {
        len = scsi_read_capacity16(cdb);
        if (scsi_cmd(d, cdb, len, 32, 1, &sk) != 0 || scsi_capacity16(d->bounce, 32, blocks, &bs) != 0) {
            return -1;
        }
    } else if (r != 0) {
        return -1;
    }
    if (bs != 512) {
        klog("virtio: scsi target %u has %u-byte blocks (only 512 supported)\n", target, bs);
        return -1;
    }
    return 0;
}

/* ---- virtio-blk ---- */
#define BLK_T_IN 0u
#define BLK_T_OUT 1u
#define BLK_T_FLUSH 4u

static int blk_req(Vdisk *d, u32 type, u64 lba, u32 n) {
    u8 *h = d->cmd;
    tweak_memset(h, 0, 16);
    h[0] = (u8)type;
    for (int i = 0; i < 8; i++) {
        h[8 + i] = (u8)(lba >> (8 * i));
    }
    d->cmd[512] = 0xFF;
    Seg seg[3];
    u32 k = 0;
    seg[k++] = (Seg){d->cmd_phys, 16, 0};
    if (n) {
        seg[k++] = (Seg){d->bounce_phys, n * 512, type == BLK_T_IN};
    }
    seg[k++] = (Seg){d->cmd_phys + 512, 1, 1};
    if (run(d, 0, seg, k) != 0) {
        return -1;
    }
    return d->cmd[512] == 0 ? 0 : -1;
}

static int blk_rw_dev(Vdisk *d, int write, u64 lba, u32 count, u8 *buf) {
    while (count) {
        u32 n = count > BOUNCE_PAGES * 8 ? BOUNCE_PAGES * 8 : count;
        if (write) {
            tweak_memcpy(d->bounce, buf, (u64)n * 512);
        }
        if (blk_req(d, write ? BLK_T_OUT : BLK_T_IN, lba, n) != 0) {
            return -1;
        }
        if (!write) {
            tweak_memcpy(buf, d->bounce, (u64)n * 512);
        }
        lba += n;
        count -= n;
        buf += (u64)n * 512;
    }
    return 0;
}

static int vblk_read(BlockDev *dev, u64 lba, u32 count, void *buf) {
    return blk_rw_dev(dev->priv, 0, lba, count, buf);
}
static int vblk_write(BlockDev *dev, u64 lba, u32 count, const void *buf) {
    return blk_rw_dev(dev->priv, 1, lba, count, (u8 *)buf);
}
static int vblk_flush(BlockDev *dev) {
    Vdisk *d = dev->priv;
    return d->can_flush ? blk_req(d, BLK_T_FLUSH, 0, 0) : 0;
}

/* ---- probing ---- */
static void name_disk(Vdisk *d, const char *prefix) {
    u32 i = 0;
    for (; prefix[i] && i < 10; i++) {
        d->dev.name[i] = prefix[i];
    }
    d->dev.name[i++] = (char)('0' + g_ndisk);
    d->dev.name[i] = 0;
}

static int start(const PciFunc *f, int scsi) {
    if (g_ndisk >= MAX_DISKS) {
        return -1;
    }
    Vdisk *d = &g_disk[g_ndisk];
    tweak_memset(d, 0, sizeof(*d));
    d->f = *f;
    d->scsi = scsi;
    name_disk(d, scsi ? "vscsi" : "vblk");
    pci_enable_dma(f);
    if (map_modern(d) == 0) {
        d->modern = 1;
    } else {
        u32 bar0 = pci_read32(f->bus, f->dev, f->fn, 0x10);
        if ((bar0 & 1) == 0) {
            klog("virtio: %u:%u.%u has neither modern registers nor a legacy I/O BAR\n", f->bus, f->dev, f->fn);
            return -1;
        }
        d->io = (u16)(bar0 & ~3u);
        /* I/O decoding (pci_enable_dma turns on memory and bus mastering). */
        u32 cmd = pci_read32(f->bus, f->dev, f->fn, 0x04);
        pci_write32(f->bus, f->dev, f->fn, 0x04, (cmd & 0xFFFF) | 1u);
    }
    u64 want = scsi ? 0 : ((1ull << BLK_F_RO) | (1ull << BLK_F_FLUSH));
    int neg = negotiate(d, want);
    if (neg < 0) {
        klog("virtio: %s feature negotiation failed\n", d->dev.name);
        set_status(d, ST_FAILED);
        return -1;
    }
    int ro = (neg >> 1) & 1;
    if (setup_queue(d, scsi ? (u16)SCSI_REQQ : 0) != 0) {
        klog("virtio: %s queue setup failed\n", d->dev.name);
        set_status(d, ST_FAILED);
        return -1;
    }
    d->cmd = dma_pages(1, &d->cmd_phys);
    d->bounce = dma_pages(BOUNCE_PAGES, &d->bounce_phys);
    if (!d->cmd || !d->bounce) {
        return -1;
    }
    set_status(d, get_status(d) | ST_DRIVER_OK);

    u64 sectors = 0;
    if (scsi) {
        d->cdb_size = cfg32(d, 24);
        d->sense_size = cfg32(d, 20);
        u32 max_target = cfg32(d, 28) >> 16;
        if (d->cdb_size < 16 || d->cdb_size > 64 || d->sense_size > 252) {
            klog("virtio: %s unusual cdb/sense sizes %u/%u\n", d->dev.name, d->cdb_size, d->sense_size);
            return -1;
        }
        int found = 0;
        for (u32 t = 0; t <= max_target && t < 8; t++) {
            if (scsi_probe_target(d, (u8)t, &sectors) == 0) {
                found = 1;
                break;
            }
        }
        if (!found) {
            klog("virtio: %s no disk on targets 0..%u\n", d->dev.name, max_target < 7 ? max_target : 7);
            return -1;
        }
        d->dev.read = scsi_read;
        d->dev.write = scsi_write;
        d->dev.flush = scsi_flush;
    } else {
        sectors = cfg64(d, 0);
        d->dev.read = vblk_read;
        d->dev.write = ro ? 0 : vblk_write;
        d->dev.flush = vblk_flush;
    }
    if (sectors == 0) {
        return -1;
    }
    d->dev.sectors = sectors;
    d->dev.priv = d;
    if (blk_register(&d->dev) != 0) {
        return -1;
    }
    g_ndisk++;
    klog("virtio: %s at %u:%u.%u (%s) sectors=%u%s%s\n", d->dev.name, f->bus, f->dev, f->fn,
         d->modern ? "modern" : "legacy", (unsigned)sectors, scsi ? "" : (ro ? " read-only" : " read-write"),
         scsi ? " scsi target" : "");
    return 0;
}

static int probe(const PciFunc *f, void *ctx) {
    (void)ctx;
    if (f->vendor != VENDOR) {
        return 0;
    }
    /* 0x1001/0x1042 block, 0x1004/0x1048 SCSI (transitional / modern). */
    if (f->device == 0x1001 || f->device == 0x1042) {
        start(f, 0);
    } else if (f->device == 0x1004 || f->device == 0x1048) {
        start(f, 1);
    }
    return 0;
}

u32 virtio_disk_init(void) {
    pci_scan(probe, 0);
    return g_ndisk;
}

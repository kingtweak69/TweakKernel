#include "kernel/drivers/nvme.h"

#include "kernel/platform/pc/pci.h"
#include "tweak/arch.h"
#include "tweak/blk.h"
#include "tweak/console.h"
#include "tweak/layout.h"
#include "tweak/pmm.h"
#include "tweak/string.h"

/* NVMe 1.x, polled (M7; writes and flush since M9).
 *
 * One admin queue pair and one I/O queue pair per controller, both 16
 * entries, completion by phase-bit polling with interrupts left disabled
 * (INTx masked, no MSI). Namespace 1 only, 512-byte LBA format only. Every
 * read goes through one 4 KiB DMA bounce page (PRP1 only, no PRP lists), so
 * a command moves at most 8 sectors. That is slow and simple; a queue-depth
 * >1 path with PRP lists is the obvious next step once interrupts exist.
 *
 * The controller sees only frames this driver allocated for it (queues,
 * identify buffer, bounce page). Completion entries are validated (command
 * id and status) before any data is trusted. */

#define REG_CAP 0x00
#define REG_CC 0x14
#define REG_CSTS 0x1C
#define REG_AQA 0x24
#define REG_ASQ 0x28
#define REG_ACQ 0x30
#define DOORBELL 0x1000

#define QDEPTH 16u
#define SPIN_LIMIT 400000000ull /* polling budget per command */
#define MMIO_PAGES 4u

typedef struct {
    u8 opcode, flags;
    u16 cid;
    u32 nsid;
    u64 rsvd;
    u64 mptr;
    u64 prp1, prp2;
    u32 cdw10, cdw11, cdw12, cdw13, cdw14, cdw15;
} NvmeCmd;
_Static_assert(sizeof(NvmeCmd) == 64, "NVMe submission entry");

typedef struct {
    u32 dw0, dw1;
    u16 sq_head, sq_id;
    u16 cid;
    u16 status; /* bit 0: phase */
} NvmeCqe;
_Static_assert(sizeof(NvmeCqe) == 16, "NVMe completion entry");

typedef struct {
    NvmeCmd *sq;
    volatile NvmeCqe *cq;
    u64 sq_phys, cq_phys;
    u16 tail, head;
    u8 phase;
    u16 qid;
} Queue;

typedef struct {
    volatile u8 *regs;
    u32 stride;
    Queue admin, io;
    u16 next_cid;
    u64 bounce_phys;
    u8 *bounce;
    BlockDev dev;
} Nvme;

#define MAX_CTRL 2
static Nvme g_ctrl[MAX_CTRL];
static u32 g_nctrl;
static u64 g_mmio_next = TWEAK_MMIO_BASE;

static u32 rd32(Nvme *c, u32 off) {
    return *(volatile u32 *)(c->regs + off);
}
static u64 rd64(Nvme *c, u32 off) {
    return (u64)rd32(c, off) | ((u64)rd32(c, off + 4) << 32);
}
static void wr32(Nvme *c, u32 off, u32 v) {
    *(volatile u32 *)(c->regs + off) = v;
}
static void wr64(Nvme *c, u32 off, u64 v) {
    wr32(c, off, (u32)v);
    wr32(c, off + 4, (u32)(v >> 32));
}

static void *dma_page(u64 *phys) {
    *phys = pmm_alloc();
    if (!*phys) {
        return 0;
    }
    void *p = arch_page_pointer(*phys, 1);
    tweak_memset(p, 0, TWEAK_PAGE_SIZE);
    return p;
}

static int queue_init(Queue *q, u16 qid) {
    q->sq = dma_page(&q->sq_phys);
    q->cq = dma_page(&q->cq_phys);
    q->tail = q->head = 0;
    q->phase = 1;
    q->qid = qid;
    return q->sq && q->cq ? 0 : -1;
}

/* Submits one command and polls for its completion. Returns the status
 * code field (0 = success) or -1 on timeout/mismatch. */
static int submit(Nvme *c, Queue *q, NvmeCmd *cmd, u32 *dw0) {
    cmd->cid = c->next_cid++;
    q->sq[q->tail] = *cmd;
    q->tail = (u16)((q->tail + 1) % QDEPTH);
    __asm__ volatile("" ::: "memory");
    wr32(c, DOORBELL + (2u * q->qid) * c->stride, q->tail);
    for (u64 spin = 0; spin < SPIN_LIMIT; spin++) {
        volatile NvmeCqe *e = &q->cq[q->head];
        u16 st = e->status;
        if ((st & 1) != q->phase) {
            arch_pause();
            continue;
        }
        __asm__ volatile("" ::: "memory");
        u16 cid = e->cid;
        u32 d0 = e->dw0;
        q->head = (u16)((q->head + 1) % QDEPTH);
        if (q->head == 0) {
            q->phase ^= 1;
        }
        wr32(c, DOORBELL + (2u * q->qid + 1) * c->stride, q->head);
        if (cid != cmd->cid) {
            return -1;
        }
        if (dw0) {
            *dw0 = d0;
        }
        return (st >> 1) & 0x7FFF;
    }
    return -1;
}

static int wait_ready(Nvme *c, u32 want, u64 cap) {
    /* CAP.TO is in 500 ms units; the spin budget is a generous stand-in
     * since interrupts are not needed (and may be masked) here. */
    u64 budget = ((cap >> 24) & 0xFF) * 50000000ull + SPIN_LIMIT;
    for (u64 i = 0; i < budget; i++) {
        u32 csts = rd32(c, REG_CSTS);
        if (csts & 2) {
            return -1; /* controller fatal status */
        }
        if ((csts & 1) == want) {
            return 0;
        }
        arch_pause();
    }
    return -1;
}

static int nvme_read(BlockDev *dev, u64 lba, u32 count, void *buf) {
    Nvme *c = dev->priv;
    u8 *out = buf;
    if (count == 0 || lba >= dev->sectors || count > dev->sectors - lba) {
        return -1;
    }
    while (count) {
        u32 n = count > 8 ? 8 : count;
        NvmeCmd cmd;
        tweak_memset(&cmd, 0, sizeof(cmd));
        cmd.opcode = 0x02; /* Read */
        cmd.nsid = 1;
        cmd.prp1 = c->bounce_phys;
        cmd.cdw10 = (u32)lba;
        cmd.cdw11 = (u32)(lba >> 32);
        cmd.cdw12 = n - 1;
        if (submit(c, &c->io, &cmd, 0) != 0) {
            return -1;
        }
        tweak_memcpy(out, c->bounce, (u64)n * BLK_SECTOR);
        out += (u64)n * BLK_SECTOR;
        lba += n;
        count -= n;
    }
    return 0;
}

static int nvme_write(BlockDev *dev, u64 lba, u32 count, const void *buf) {
    Nvme *c = dev->priv;
    const u8 *in = buf;
    if (count == 0 || lba >= dev->sectors || count > dev->sectors - lba) {
        return -1;
    }
    while (count) {
        u32 n = count > 8 ? 8 : count;
        tweak_memcpy(c->bounce, in, (u64)n * BLK_SECTOR);
        NvmeCmd cmd;
        tweak_memset(&cmd, 0, sizeof(cmd));
        cmd.opcode = 0x01; /* Write */
        cmd.nsid = 1;
        cmd.prp1 = c->bounce_phys;
        cmd.cdw10 = (u32)lba;
        cmd.cdw11 = (u32)(lba >> 32);
        cmd.cdw12 = n - 1;
        if (submit(c, &c->io, &cmd, 0) != 0) {
            return -1;
        }
        in += (u64)n * BLK_SECTOR;
        lba += n;
        count -= n;
    }
    return 0;
}

static int nvme_flush(BlockDev *dev) {
    Nvme *c = dev->priv;
    NvmeCmd cmd;
    tweak_memset(&cmd, 0, sizeof(cmd));
    cmd.opcode = 0x00; /* Flush: the volatile write cache reaches media */
    cmd.nsid = 1;
    return submit(c, &c->io, &cmd, 0) == 0 ? 0 : -1;
}

static int start(const PciFunc *f) {
    if (g_nctrl >= MAX_CTRL) {
        return -1;
    }
    Nvme *c = &g_ctrl[g_nctrl];
    tweak_memset(c, 0, sizeof(*c));
    u64 bar = pci_bar_mem(f, 0);
    if (!bar || (bar & 0xFFF)) {
        klog("nvme: %u:%u.%u no usable BAR0\n", f->bus, f->dev, f->fn);
        return -1;
    }
    if (g_mmio_next + MMIO_PAGES * TWEAK_PAGE_SIZE > TWEAK_MMIO_BASE + TWEAK_MMIO_SIZE) {
        return -1;
    }
    u64 va = g_mmio_next;
    for (u32 i = 0; i < MMIO_PAGES; i++) {
        if (arch_map_mmio(va + i * TWEAK_PAGE_SIZE, bar + i * TWEAK_PAGE_SIZE) != 0) {
            return -1;
        }
    }
    g_mmio_next += MMIO_PAGES * TWEAK_PAGE_SIZE;
    c->regs = (volatile u8 *)(uptr)va;
    pci_enable_dma(f);
    u64 cap = rd64(c, REG_CAP);
    c->stride = 4u << ((cap >> 32) & 0xF);
    u32 mpsmin = (u32)((cap >> 48) & 0xF);
    if (mpsmin != 0 || ((cap >> 37) & 1) == 0 || DOORBELL + 4 * c->stride > MMIO_PAGES * TWEAK_PAGE_SIZE) {
        klog("nvme: unsupported controller cap=%p\n", (void *)cap);
        return -1;
    }
    wr32(c, REG_CC, rd32(c, REG_CC) & ~1u);
    if (wait_ready(c, 0, cap) != 0) {
        klog("nvme: controller did not disable\n");
        return -1;
    }
    if (queue_init(&c->admin, 0) != 0 || queue_init(&c->io, 1) != 0) {
        return -1;
    }
    c->bounce = dma_page(&c->bounce_phys);
    if (!c->bounce) {
        return -1;
    }
    wr32(c, REG_AQA, ((QDEPTH - 1) << 16) | (QDEPTH - 1));
    wr64(c, REG_ASQ, c->admin.sq_phys);
    wr64(c, REG_ACQ, c->admin.cq_phys);
    /* EN, NVM command set, 4 KiB pages, round-robin, SQES 2^6, CQES 2^4. */
    wr32(c, REG_CC, 1u | (6u << 16) | (4u << 20));
    if (wait_ready(c, 1, cap) != 0) {
        klog("nvme: controller did not become ready\n");
        return -1;
    }
    NvmeCmd cmd;
    /* Identify namespace 1 into the bounce page. */
    tweak_memset(&cmd, 0, sizeof(cmd));
    cmd.opcode = 0x06;
    cmd.nsid = 1;
    cmd.prp1 = c->bounce_phys;
    cmd.cdw10 = 0; /* CNS 0: namespace */
    if (submit(c, &c->admin, &cmd, 0) != 0) {
        klog("nvme: identify namespace failed\n");
        return -1;
    }
    const u8 *id = c->bounce;
    u64 nsze = 0;
    for (int i = 7; i >= 0; i--) {
        nsze = (nsze << 8) | id[i];
    }
    u32 fmt = id[26] & 0xF;
    u32 lbads = id[128 + fmt * 4 + 2];
    if (nsze == 0 || lbads != 9) {
        klog("nvme: namespace 1 unusable size=%u lbads=%u\n", (unsigned)nsze, lbads);
        return -1;
    }
    /* Create the I/O completion queue, then the submission queue on it. */
    tweak_memset(&cmd, 0, sizeof(cmd));
    cmd.opcode = 0x05;
    cmd.prp1 = c->io.cq_phys;
    cmd.cdw10 = ((QDEPTH - 1) << 16) | 1;
    cmd.cdw11 = 1; /* physically contiguous, interrupts off */
    if (submit(c, &c->admin, &cmd, 0) != 0) {
        klog("nvme: create I/O CQ failed\n");
        return -1;
    }
    tweak_memset(&cmd, 0, sizeof(cmd));
    cmd.opcode = 0x01;
    cmd.prp1 = c->io.sq_phys;
    cmd.cdw10 = ((QDEPTH - 1) << 16) | 1;
    cmd.cdw11 = (1u << 16) | 1;
    if (submit(c, &c->admin, &cmd, 0) != 0) {
        klog("nvme: create I/O SQ failed\n");
        return -1;
    }
    c->dev.name[0] = 'n';
    c->dev.name[1] = 'v';
    c->dev.name[2] = 'm';
    c->dev.name[3] = 'e';
    c->dev.name[4] = (char)('0' + g_nctrl);
    c->dev.name[5] = 0;
    c->dev.sectors = nsze;
    c->dev.read = nvme_read;
    /* Namespace attribute NSATTR bit 0: write protected. */
    int ro = (id[99] & 1) != 0;
    c->dev.write = ro ? 0 : nvme_write;
    c->dev.flush = nvme_flush;
    c->dev.priv = c;
    if (blk_register(&c->dev) != 0) {
        return -1;
    }
    g_nctrl++;
    klog("nvme: %s at %u:%u.%u bar=%p sectors=%u %s\n", c->dev.name, f->bus, f->dev, f->fn, (void *)bar,
         (unsigned)nsze, ro ? "read-only" : "read-write");
    return 0;
}

static int probe(const PciFunc *f, void *ctx) {
    (void)ctx;
    if (f->class_code == 0x01 && f->subclass == 0x08 && f->prog_if == 0x02) {
        start(f);
    }
    return 0;
}

u32 nvme_init(void) {
    pci_scan(probe, 0);
    return g_nctrl;
}

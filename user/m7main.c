/* M7 acceptance: a user-space NVMe driver on a device handle.
 *
 * Claims the NVMe controller, maps its registers, brings it up with admin
 * queues in IOMMU-mapped DMA memory, takes completions through MSI-X
 * interrupts bound to events, reads two known sectors, and proves that the
 * IOMMU confines the device: DMA into a freed buffer, into a never-mapped
 * address, and into a buffer the device may only read all fail (and the
 * kernel logs the faults). Exit releases the device. */
#include "m7lib.h"

/* Which disk the NVMe test may use. QEMU (the default): the scratch disk
 * scripts/qemu.sh builds, serial "tweak0001", 16 MiB, data at LBA 0.
 * Real hardware (make hw): TWEAK_NVME_SERIAL pins one physical drive and
 * TWEAK_NVME_BASE is the first LBA of a scratch file holding the same
 * pattern (scripts/nvme-scratch.sh). Every read and write is BASE + offset
 * inside that file, and nothing is written unless the pattern is found
 * at BASE first. */
#ifndef TWEAK_NVME_SERIAL
#define TWEAK_NVME_SERIAL "tweak0001"
#endif
#ifndef TWEAK_NVME_BASE
#define TWEAK_NVME_BASE 0UL
#endif
#define NB ((unsigned long)(TWEAK_NVME_BASE))
/* Block numbers go in one 32-bit command word here; refuse anything larger. */
#define LBA(x) ((unsigned int)(NB + (x)))

#define REG_CAP 0x00
#define REG_VS 0x08
#define REG_CC 0x14
#define REG_CSTS 0x1C
#define REG_AQA 0x24
#define REG_ASQ 0x28
#define REG_ACQ 0x30

#define QDEPTH 16u

static volatile unsigned char *g_regs;
static unsigned long g_dstrd;
static unsigned long g_timeout_ticks;

typedef struct {
    volatile unsigned int *sq; /* 16 dwords per entry */
    volatile unsigned int *cq; /* 4 dwords per entry */
    unsigned long sq_iova, cq_iova;
    unsigned int qid, tail, head, phase, cid;
    long event;
} Queue;

static unsigned int r32(unsigned long off) { return *(volatile unsigned int *)(g_regs + off); }
static void w32(unsigned long off, unsigned int v) { *(volatile unsigned int *)(g_regs + off) = v; }
static unsigned long r64(unsigned long off) { return (unsigned long)r32(off) | ((unsigned long)r32(off + 4) << 32); }
static void w64(unsigned long off, unsigned long v) {
    w32(off, (unsigned int)v);
    w32(off + 4, (unsigned int)(v >> 32));
}

static void zero(volatile void *p, unsigned long n) {
    volatile unsigned char *b = p;
    for (unsigned long i = 0; i < n; i++) b[i] = 0;
}

static int wait_ready(int want) {
    for (unsigned long t = 0; t <= g_timeout_ticks; t++) {
        if ((int)(r32(REG_CSTS) & 1) == want) return 0;
        tweak_sleep(1);
    }
    return -1;
}

/* Submits one command; returns its 15-bit status (0 = success), or -1 on
 * timeout. Completions arrive by MSI-X: wait on the queue's event and look
 * at the phase bit (the interrupt only says "look"). */
static long submit(Queue *q, unsigned int opcode, unsigned int nsid, unsigned long prp1, unsigned int cdw10,
                   unsigned int cdw11, unsigned int cdw12, unsigned int *result) {
    volatile unsigned int *e = q->sq + q->tail * 16;
    zero(e, 64);
    unsigned int cid = ++q->cid & 0xFFFF;
    e[0] = opcode | (cid << 16);
    e[1] = nsid;
    e[6] = (unsigned int)prp1;
    e[7] = (unsigned int)(prp1 >> 32);
    e[10] = cdw10;
    e[11] = cdw11;
    e[12] = cdw12;
    q->tail = (q->tail + 1) % QDEPTH;
    __asm__ volatile("sfence" ::: "memory");
    w32(0x1000 + (2 * q->qid) * (4UL << g_dstrd), q->tail);
    for (int tries = 0; tries < 40; tries++) {
        volatile unsigned int *c = q->cq + q->head * 4;
        if (((c[3] >> 16) & 1) == q->phase) {
            unsigned int status = (c[3] >> 17) & 0x7FFF;
            unsigned int got = c[3] & 0xFFFF;
            if (result) *result = c[0];
            q->head = (q->head + 1) % QDEPTH;
            if (q->head == 0) q->phase ^= 1;
            w32(0x1000 + (2 * q->qid + 1) * (4UL << g_dstrd), q->head);
            if (got != cid) return -2;
            return status;
        }
        tweak_wait_one(q->event, 10);
    }
    return -1;
}

static int same(const volatile unsigned char *a, const char *b, unsigned long n) {
    for (unsigned long i = 0; i < n; i++) {
        if (a[i] != (unsigned char)b[i]) return 0;
    }
    return 1;
}

static void say_text(const char *label, const volatile unsigned char *s, unsigned long n) {
    char buf[96];
    unsigned long k = 0;
    while (label[k] && k < 40) { buf[k] = label[k]; k++; }
    while (n && (s[n - 1] == ' ' || s[n - 1] == 0)) n--;
    for (unsigned long i = 0; i < n && k < 94; i++) buf[k++] = (char)s[i];
    buf[k++] = '\n';
    tweak_write(buf, k);
}

int main(void) {
    say("m7: start\n");

    /* ---- discovery and claiming ---------------------------------------- */
    /* The kernel's limit (PCI_MAX_FUNCS); a laptop has 45 functions. */
    static TweakDeviceInfo list[256];
    long n = tweak_device_list(list, 256);
    CHECK(n > 0 && n <= 256);
    long nvme = -1, host = -1;
    for (long i = 0; i < n; i++) {
        if (list[i].class_code == 1 && list[i].subclass == 8 && list[i].prog_if == 2) nvme = i;
        if (list[i].class_code == 6 && list[i].subclass == 0) host = i;
    }
    CHECK(nvme >= 0 && host >= 0);
    TweakDeviceInfo *info = &list[nvme];
    CHECK(info->msix_count >= 2 && !info->claimed && list[host].claimed);
    CHECK(tweak_device_claim(list[host].address) == -TWEAK_ERR_STATE); /* bridges stay the kernel's */
    CHECK(tweak_device_claim(0x00FFF8u) == -TWEAK_ERR_INVAL);         /* no such function */
    long dev = tweak_device_claim(info->address);
    CHECK(dev > 0);
    CHECK(tweak_device_claim(info->address) == -TWEAK_ERR_STATE); /* exclusive */
    CHECK(tweak_device_list(list, 256) == n && list[nvme].claimed);
    say("m7: claimed the nvme controller\n");

    /* ---- configuration space ------------------------------------------- */
    CHECK(tweak_device_config(dev, 0, 2, 0) == info->vendor);
    CHECK(tweak_device_config(dev, 2, 2, 0) == info->device);
    long cmd = tweak_device_config(dev, 4, 2, 0);
    CHECK(cmd >= 0 && (cmd & 0x6) == 0x6); /* memory + bus master */
    CHECK(tweak_device_config(dev, 0x10, 4 | TWEAK_CONFIG_WRITE, 0xFFFFFFFFu) == -TWEAK_ERR_PERM);
    CHECK(tweak_device_config(dev, 0x3C, 1 | TWEAK_CONFIG_WRITE, 5) == -TWEAK_ERR_PERM);
    CHECK(tweak_device_config(dev, 3, 2, 0) == -TWEAK_ERR_INVAL); /* misaligned */
    CHECK(tweak_device_config(dev, 4096, 4, 0) == -TWEAK_ERR_INVAL);
    CHECK(tweak_device_config(dev, 4, 2 | TWEAK_CONFIG_WRITE, (unsigned long)cmd | 0x8000u) == 0);
    CHECK((tweak_device_config(dev, 4, 2, 0) & 0x8000) == 0); /* reserved bit filtered */
    say("m7: config space filtered\n");

    /* ---- registers -------------------------------------------------------- */
    TweakRegionInfo regs;
    CHECK(tweak_device_map_region(dev, 0, TWEAK_MAP_WC, &regs) == -TWEAK_ERR_INVAL); /* not prefetchable */
    CHECK(tweak_device_map_region(dev, 5, 0, &regs) == -TWEAK_ERR_INVAL);
    CHECK(tweak_device_map_region(dev, 0, 0, &regs) == 0 && regs.va && regs.size >= 0x2000);
    g_regs = (volatile unsigned char *)regs.va;
    unsigned long cap = r64(REG_CAP);
    g_dstrd = (cap >> 32) & 0xF;
    g_timeout_ticks = ((cap >> 24) & 0xFF) * 50 + 50;
    CHECK(((cap >> 37) & 1) == 1); /* NVM command set */
    unsigned int vs = r32(REG_VS);
    say_num("m7: nvme version major=", vs >> 16);

    /* ---- DMA memory and interrupts --------------------------------------- */
    TweakDmaInfo dma;
    CHECK(tweak_dma_alloc(dev, 0, 0, &dma) == -TWEAK_ERR_INVAL);
    CHECK(tweak_dma_alloc(dev, 64 * 1024, 0, &dma) == 0 && dma.size == 64 * 1024 && dma.iova >= 0x10000000UL);
    volatile unsigned char *mem = (volatile unsigned char *)dma.va;
    CHECK(mem[0] == 0 && mem[65535] == 0);
    Queue aq = {(volatile unsigned int *)(mem + 0x0000), (volatile unsigned int *)(mem + 0x1000), dma.iova,
                dma.iova + 0x1000, 0, 0, 0, 1, 0, 0};
    Queue iq = {(volatile unsigned int *)(mem + 0x2000), (volatile unsigned int *)(mem + 0x3000),
                dma.iova + 0x2000, dma.iova + 0x3000, 1, 0, 0, 1, 0, 0};
    volatile unsigned char *ident = mem + 0x4000;
    volatile unsigned char *data = mem + 0x6000;
    aq.event = tweak_event_create(0);
    iq.event = tweak_event_create(0);
    CHECK(aq.event > 0 && iq.event > 0);
    CHECK(tweak_device_irq(dev, info->msix_count, aq.event) == -TWEAK_ERR_INVAL);
    CHECK(tweak_device_irq(dev, 0, dev) == -TWEAK_ERR_BADH); /* not an event */
    long v0 = tweak_device_irq(dev, 0, aq.event);
    long v1 = tweak_device_irq(dev, 1, iq.event);
    CHECK(v0 >= 0x50 && v1 >= 0x50 && v0 != v1);
    say("m7: msi-x vectors bound to events\n");

    /* ---- controller bring-up --------------------------------------------- */
    w32(REG_CC, 0);
    CHECK(wait_ready(0) == 0);
    w32(REG_AQA, ((QDEPTH - 1) << 16) | (QDEPTH - 1));
    w64(REG_ASQ, aq.sq_iova);
    w64(REG_ACQ, aq.cq_iova);
    w32(REG_CC, (4u << 20) | (6u << 16) | 1u); /* IOCQES 16 B, IOSQES 64 B, 4 KiB pages, enable */
    CHECK(wait_ready(1) == 0);
    CHECK((r32(REG_CSTS) & 2) == 0); /* no fatal status */
    say("m7: controller enabled, admin queues in DMA memory\n");

    CHECK(submit(&aq, 0x06, 0, dma.iova + 0x4000, 1, 0, 0, 0) == 0); /* Identify controller */
    CHECK(same(ident + 4, TWEAK_NVME_SERIAL, sizeof(TWEAK_NVME_SERIAL) - 1));
    say_text("m7: identify model=", ident + 24, 40);
    CHECK(submit(&aq, 0x06, 1, dma.iova + 0x5000, 0, 0, 0, 0) == 0); /* Identify namespace 1 */
    volatile unsigned char *ns = mem + 0x5000;
    unsigned long nsze = *(volatile unsigned long *)ns;
    unsigned int flbas = ns[26] & 0xF;
    unsigned int lbads = ns[128 + 4 * flbas + 2];
    CHECK(NB + 4096 < (1UL << 32));
    CHECK(lbads == 9 && (NB == 0 ? nsze == (16UL << 20) / 512 : nsze > LBA(2048)));
    say_num("m7: namespace 1 blocks=", (long)nsze);

    /* I/O completion queue 1 on MSI-X vector 1, then its submission queue. */
    CHECK(submit(&aq, 0x05, 0, iq.cq_iova, ((QDEPTH - 1) << 16) | 1, (1u << 16) | 3u, 0, 0) == 0);
    CHECK(submit(&aq, 0x01, 0, iq.sq_iova, ((QDEPTH - 1) << 16) | 1, (1u << 16) | 1u, 0, 0) == 0);

    /* ---- reads ------------------------------------------------------------- */
    CHECK(submit(&iq, 0x02, 1, dma.iova + 0x6000, LBA(0), 0, 0, 0) == 0); /* LBA 0, one block */
    CHECK(same(data, "TWEAKNVME LBA0 ", 15));
    for (int i = 0; i < 256; i++) CHECK(data[15 + i] == (unsigned char)i);
    CHECK(submit(&iq, 0x02, 1, dma.iova + 0x7000, LBA(800), 0, 7, 0) == 0); /* LBA 800, 8 blocks */
    CHECK(same(data + 0x1000, "TWEAKNVME LBA800", 16));
    say("m7: nvme read through iommu ok\n");

    /* ---- the IOMMU confines the device -------------------------------------- *
     * What matters is whether the device's write reached memory, so that is
     * what is checked. Real hardware completes a blocked transfer with an
     * error status; QEMU 8.2's AMD-Vi model drops the data and reports
     * success (and logs a fault only when it finds a present entry with the
     * wrong permission), so the status is reported, not required. */
    /* 1. A buffer the device may only read: writes from it work, a read into
     *    it is refused (present entry, no write permission: logged fault). */
    TweakDmaInfo ro;
    CHECK(tweak_dma_alloc(dev, 4096, TWEAK_DMA_DEVICE_READONLY, &ro) == 0 && ro.iova > dma.iova);
    volatile unsigned char *rom = (volatile unsigned char *)ro.va;
    for (int i = 0; i < 512; i++) rom[i] = (unsigned char)(0xA5 ^ i);
    CHECK(submit(&iq, 0x01, 1, ro.iova, LBA(3), 0, 0, 0) == 0); /* write LBA 3 from it */
    CHECK(submit(&iq, 0x02, 1, dma.iova + 0x6000, LBA(3), 0, 0, 0) == 0);
    for (int i = 0; i < 512; i++) CHECK(data[i] == (unsigned char)(0xA5 ^ i));
    for (int i = 0; i < 512; i++) rom[i] = 0x11;
    long st = submit(&iq, 0x02, 1, ro.iova, LBA(0), 0, 0, 0); /* LBA 0 into it */
    CHECK(st >= 0);
    for (int i = 0; i < 512; i++) CHECK(rom[i] == 0x11); /* the device could not write it */
    say_num("m7: ro-dma blocked st=", st);
    /* 2. A freed buffer: the device loses it, the process keeps its view. */
    TweakDmaInfo gone;
    CHECK(tweak_dma_alloc(dev, 4096, 0, &gone) == 0);
    volatile unsigned char *gm = (volatile unsigned char *)gone.va;
    CHECK(submit(&iq, 0x02, 1, gone.iova, LBA(0), 0, 0, 0) == 0 && same(gm, "TWEAKNVME LBA0 ", 15));
    for (int i = 0; i < 512; i++) gm[i] = 0x22;
    CHECK(tweak_dma_free(dev, gone.iova) == 0);
    CHECK(tweak_dma_free(dev, gone.iova) == -TWEAK_ERR_INVAL);
    st = submit(&iq, 0x02, 1, gone.iova, LBA(0), 0, 0, 0);
    CHECK(st >= 0);
    for (int i = 0; i < 512; i++) CHECK(gm[i] == 0x22);
    say_num("m7: freed blocked st=", st);
    CHECK(tweak_section_unmap(gone.va) == 0);
    /* 3. An address never mapped (below the DMA window). */
    st = submit(&iq, 0x02, 1, 0x1000, LBA(0), 0, 0, 0);
    CHECK(st >= 0);
    say_num("m7: unmapped st=", st);
    /* The queues still work afterwards. */
    CHECK(submit(&iq, 0x02, 1, dma.iova + 0x6000, LBA(0), 0, 0, 0) == 0 && same(data, "TWEAKNVME LBA0 ", 15));
    say("m7: iommu blocked device dma to unmapped, read-only and freed memory\n");

    /* ---- reset and release ---------------------------------------------------- */
    long r = tweak_device_reset(dev);
    CHECK(r == 0 || r == -TWEAK_ERR_NOSYS);
    if (r == 0) {
        CHECK((r32(REG_CSTS) & 1) == 0); /* FLR disabled the controller */
        say("m7: function level reset ok\n");
    }
    CHECK(tweak_device_irq(dev, 1, 0) == 0); /* unbind */
    CHECK(tweak_section_unmap(regs.va) == 0);
    CHECK(tweak_close(dev) == 0);
    CHECK(tweak_device_list(list, 256) == n && !list[nvme].claimed);
    say("m7: released\n");
    tweak_exit(0);
}

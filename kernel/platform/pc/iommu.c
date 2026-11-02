#include "tweak/iommu.h"
#include "kernel/platform/pc/apic.h"
#include "tweak/acpi.h"
#include "tweak/arch.h"
#include "tweak/console.h"
#include "tweak/heap.h"
#include "tweak/layout.h"
#include "tweak/pci.h"
#include "tweak/pmm.h"
#include "tweak/string.h"
#include "tweak/vmm.h"
#include "tweak/x86.h"

/* MMIO registers (AMD IOMMU specification, rev 3). */
#define R_DEVTAB 0x0000u
#define R_CMDBUF 0x0008u
#define R_EVTLOG 0x0010u
#define R_CONTROL 0x0018u
#define R_EFR 0x0030u
#define R_CMD_HEAD 0x2000u
#define R_CMD_TAIL 0x2008u
#define R_EVT_HEAD 0x2010u
#define R_EVT_TAIL 0x2018u
#define R_STATUS 0x2020u

#define CTL_IOMMU_EN (1ULL << 0)
#define CTL_EVTLOG_EN (1ULL << 2)
#define CTL_EVTINT_EN (1ULL << 3)
#define CTL_COHERENT (1ULL << 10)
#define CTL_CMDBUF_EN (1ULL << 12)

#define ST_EVT_OVERFLOW (1ULL << 0)
#define ST_EVT_INT (1ULL << 1)

#define DTE_V (1ULL << 0)
#define DTE_TV (1ULL << 1)
#define DTE_MODE_SHIFT 9
#define DTE_IR (1ULL << 61)
#define DTE_IW (1ULL << 62)

#define DEVTAB_ENTRIES 65536u
#define DEVTAB_PAGES (DEVTAB_ENTRIES * 32u / 4096u)
#define RING_BYTES 4096u /* 256 entries of 16 bytes: length code 8 */
#define MAX_DOMAINS 64u
#define MAX_FAULT_SLOTS 32u
#define IOMMU_VECTOR 0x40u

struct IommuDomain {
    IoPt pt;
    u16 id;
    u16 used;
    u32 devices;
};

static u64 g_mmio;
static u64 *g_devtab;
static u8 *g_cmd;
static u8 *g_evt;
static volatile u64 *g_sem;
static u64 g_sem_phys;
static u64 g_seq;
static int g_on;
static u16 g_self_bdf;
static IommuDomain g_dom[MAX_DOMAINS];
static struct {
    u16 bdf;
    u32 count;
} g_faults[MAX_FAULT_SLOTS];
static u32 g_events;

static u64 rd(u32 r) {
    return mmio_read64(g_mmio + r);
}

static void wr(u32 r, u64 v) {
    mmio_write64(g_mmio + r, v);
}

static int submit(u32 w0, u32 w1, u32 w2, u32 w3) {
    u32 tail = (u32)rd(R_CMD_TAIL) & 0x7FFF0u;
    u32 next = (tail + 16) % RING_BYTES;
    for (u64 spin = 0; ((u32)rd(R_CMD_HEAD) & 0x7FFF0u) == next; spin++) {
        if (spin > 100000000ULL) {
            klog("iommu: command buffer stuck\n");
            return -1;
        }
        arch_pause();
    }
    volatile u32 *e = (volatile u32 *)(g_cmd + tail);
    e[0] = w0;
    e[1] = w1;
    e[2] = w2;
    e[3] = w3;
    __asm__ volatile("sfence" ::: "memory");
    wr(R_CMD_TAIL, next);
    return 0;
}

/* COMPLETION_WAIT with a store: every earlier command has finished when
 * the IOMMU writes the sequence number. */
static int sync_cmds(void) {
    u64 want = ++g_seq;
    if (submit((u32)(g_sem_phys & 0xFFFFFFF8u) | 1u, (u32)((g_sem_phys >> 32) & 0xFFFFFu) | (1u << 28), (u32)want,
               (u32)(want >> 32)) != 0) {
        return -1;
    }
    for (u64 spin = 0; *g_sem != want; spin++) {
        if (spin > 200000000ULL) {
            klog("iommu: completion wait timed out\n");
            return -1;
        }
        arch_pause();
    }
    return 0;
}

static int inv_dte(u16 bdf) {
    return submit(bdf, 2u << 28, 0, 0);
}

static int inv_domain(u16 domid) {
    /* S=1, PDE=1, address 0x7FFF_FFFF_FFFF_F000: every page of the domain. */
    return submit(0, domid | (3u << 28), 0xFFFFF000u | 3u, 0x7FFFFFFFu);
}

static void dte_write(u16 bdf, u64 q0, u64 q1) {
    volatile u64 *d = (volatile u64 *)&g_devtab[(u64)bdf * 4];
    d[0] = 0; /* invalid while the rest changes */
    __asm__ volatile("" ::: "memory");
    d[3] = 0;
    d[2] = 0;
    d[1] = q1;
    __asm__ volatile("" ::: "memory");
    d[0] = q0;
}

static void count_fault(u16 bdf) {
    for (u32 i = 0; i < MAX_FAULT_SLOTS; i++) {
        if (g_faults[i].count && g_faults[i].bdf == bdf) {
            g_faults[i].count++;
            return;
        }
    }
    for (u32 i = 0; i < MAX_FAULT_SLOTS; i++) {
        if (g_faults[i].count == 0) {
            g_faults[i].bdf = bdf;
            g_faults[i].count = 1;
            return;
        }
    }
}

u32 iommu_faults(u16 bdf) {
    for (u32 i = 0; i < MAX_FAULT_SLOTS; i++) {
        if (g_faults[i].count && g_faults[i].bdf == bdf) {
            return g_faults[i].count;
        }
    }
    return 0;
}

static const char *event_name(u32 code) {
    static const char *names[] = {"?",          "illegal-dte",     "io-page-fault", "devtab-hw-error",
                                  "pt-hw-error", "illegal-command", "cmd-hw-error",  "iotlb-timeout",
                                  "invalid-device-request"};
    return code < sizeof(names) / sizeof(names[0]) ? names[code] : "event";
}

void iommu_poll_events(void) {
    if (!g_on) {
        return;
    }
    u32 head = (u32)rd(R_EVT_HEAD) & 0x7FFF0u;
    u32 tail = (u32)rd(R_EVT_TAIL) & 0x7FFF0u;
    while (head != tail) {
        const volatile u32 *e = (const volatile u32 *)(g_evt + head);
        u32 code = e[1] >> 28;
        u16 dev = (u16)e[0];
        u64 addr = (u64)e[2] | ((u64)e[3] << 32);
        if (code == 2 || code == 1 || code == 8) {
            count_fault(dev);
        }
        if (g_events < 64) {
            klog("iommu: %s dev=%x:%x.%u domain=%u addr=%p flags=%x\n", event_name(code), (unsigned)(dev >> 8),
                 (unsigned)((dev >> 3) & 31), (unsigned)(dev & 7), (unsigned)(e[1] & 0xFFFF), (void *)addr,
                 (unsigned)((e[1] >> 16) & 0xFFF));
        } else if (g_events == 64) {
            klog("iommu: further events not logged\n");
        }
        g_events++;
        head = (head + 16) % RING_BYTES;
        wr(R_EVT_HEAD, head);
    }
    u64 st = rd(R_STATUS);
    if (st & (ST_EVT_OVERFLOW | ST_EVT_INT)) {
        wr(R_STATUS, st & (ST_EVT_OVERFLOW | ST_EVT_INT)); /* write-1-to-clear */
        if (st & ST_EVT_OVERFLOW) {
            /* The log stops on overflow: restart it. */
            u64 c = rd(R_CONTROL);
            wr(R_CONTROL, c & ~CTL_EVTLOG_EN);
            wr(R_EVT_HEAD, 0);
            wr(R_EVT_TAIL, 0);
            wr(R_CONTROL, c);
            klog("iommu: event log overflowed, restarted\n");
        }
    }
}

static void iommu_irq(u8 vector) {
    (void)vector;
    iommu_poll_events();
    lapic_eoi();
}

/* Points the IOMMU's own MSI at IOMMU_VECTOR. */
static void setup_msi(void) {
    if (!apic_active()) {
        return;
    }
    PciFunc *f = pci_find(0, (u8)(g_self_bdf >> 8), (u8)((g_self_bdf >> 3) & 31), (u8)(g_self_bdf & 7));
    if (!f || !f->cap_msi) {
        klog("iommu: no msi capability, events are polled\n");
        return;
    }
    u64 addr;
    u32 data;
    apic_msi_message(IOMMU_VECTOR, &addr, &data);
    u16 ctl = pci_read16(f, (u16)(f->cap_msi + 2));
    pci_write32(f, (u16)(f->cap_msi + 4), (u32)addr);
    if (ctl & (1u << 7)) {
        pci_write32(f, (u16)(f->cap_msi + 8), (u32)(addr >> 32));
        pci_write16(f, (u16)(f->cap_msi + 12), (u16)data);
    } else {
        pci_write16(f, (u16)(f->cap_msi + 8), (u16)data);
    }
    arch_irq_install(IOMMU_VECTOR, iommu_irq);
    pci_write16(f, (u16)(f->cap_msi + 2), (u16)((ctl & ~(7u << 4)) | 1u));
    wr(R_CONTROL, rd(R_CONTROL) | CTL_EVTINT_EN);
}

static u64 ring_alloc(void) {
    u64 p = pmm_alloc();
    if (p) {
        tweak_memset((void *)(uptr)vmm_hhdm(p), 0, 4096);
    }
    return p;
}

int iommu_init(void) {
    const AcpiHeader *ivrs = acpi_find("IVRS", 0);
    if (!ivrs) {
        klog("iommu: no IVRS table, DMA is not confined\n");
        return -1;
    }
    const u8 *p = (const u8 *)ivrs;
    u32 off = 48;
    u64 base = 0;
    u32 ivhd = 0;
    u32 ivmd = 0;
    u8 type = 0;
    while (off + 4 <= ivrs->length) {
        u8 t = p[off];
        u16 len = *(const u16 *)(p + off + 2);
        if (len < 4 || off + len > ivrs->length) {
            break;
        }
        if ((t == 0x10 || t == 0x11 || t == 0x40) && len >= 24) {
            ivhd++;
            u16 seg = *(const u16 *)(p + off + 16);
            if (!base && seg == 0) {
                base = *(const u64 *)(p + off + 8);
                g_self_bdf = *(const u16 *)(p + off + 4);
                type = t;
            }
        } else if (t >= 0x20 && t <= 0x22) {
            ivmd++;
        }
        off += len;
    }
    if (!base) {
        klog("iommu: IVRS has no IVHD for segment 0\n");
        return -1;
    }
    g_mmio = vmm_map_mmio(base, 0x4000, TWEAK_VMM_UC);
    u64 dt = pmm_alloc_contig(DEVTAB_PAGES, 1);
    u64 cmd = ring_alloc();
    u64 evt = ring_alloc();
    g_sem_phys = ring_alloc();
    if (!g_mmio || !dt || !cmd || !evt || !g_sem_phys) {
        klog("iommu: out of memory\n");
        return -1;
    }
    g_devtab = (u64 *)(uptr)vmm_hhdm(dt);
    g_cmd = (u8 *)(uptr)vmm_hhdm(cmd);
    g_evt = (u8 *)(uptr)vmm_hhdm(evt);
    g_sem = (volatile u64 *)(uptr)vmm_hhdm(g_sem_phys);
    /* Every function blocked: valid, translated, mode 0, no permissions. */
    for (u32 i = 0; i < DEVTAB_ENTRIES; i++) {
        g_devtab[i * 4] = DTE_V | DTE_TV;
        g_devtab[i * 4 + 1] = 0;
        g_devtab[i * 4 + 2] = 0;
        g_devtab[i * 4 + 3] = 0;
    }
    wr(R_CONTROL, 0);
    wr(R_DEVTAB, dt | (DEVTAB_PAGES - 1));
    wr(R_CMDBUF, cmd | (8ULL << 56));
    wr(R_EVTLOG, evt | (8ULL << 56));
    wr(R_CMD_HEAD, 0);
    wr(R_CMD_TAIL, 0);
    wr(R_EVT_HEAD, 0);
    wr(R_EVT_TAIL, 0);
    wr(R_STATUS, ST_EVT_OVERFLOW | ST_EVT_INT);
    wr(R_CONTROL, CTL_CMDBUF_EN | CTL_EVTLOG_EN | CTL_COHERENT);
    wr(R_CONTROL, CTL_CMDBUF_EN | CTL_EVTLOG_EN | CTL_COHERENT | CTL_IOMMU_EN);
    g_on = 1;
    for (u32 i = 0; i < MAX_DOMAINS; i++) {
        g_dom[i].used = 0;
    }
    if (sync_cmds() != 0) {
        g_on = 0;
        wr(R_CONTROL, 0);
        return -1;
    }
    setup_msi();
    klog("iommu: amd-vi ivhd=%x at %p self=%x:%x.%u efr=%p ivhd-blocks=%u ivmd=%u, all devices blocked\n",
         (unsigned)type, (void *)base, (unsigned)(g_self_bdf >> 8), (unsigned)((g_self_bdf >> 3) & 31),
         (unsigned)(g_self_bdf & 7), (void *)rd(R_EFR), (unsigned)ivhd, (unsigned)ivmd);
    return 0;
}

int iommu_present(void) {
    return g_on;
}

IommuDomain *iommu_domain_new(void) {
    if (!g_on) {
        return 0;
    }
    for (u32 i = 0; i < MAX_DOMAINS; i++) {
        if (!g_dom[i].used) {
            IommuDomain *d = &g_dom[i];
            if (iopt_init(&d->pt) != 0) {
                return 0;
            }
            d->used = 1;
            d->id = (u16)(i + 1); /* 0 stays the blocked entries' id */
            d->devices = 0;
            return d;
        }
    }
    return 0;
}

u16 iommu_domain_id(const IommuDomain *d) {
    return d ? d->id : 0;
}

int iommu_map(IommuDomain *d, u64 iova, u64 phys, u64 len, int write) {
    if (!d || !d->used || len == 0 || ((iova | phys | len) & 0xFFF) || iova + len < iova) {
        return -1;
    }
    for (u64 o = 0; o < len; o += TWEAK_PAGE_SIZE) {
        int rc = iopt_map(&d->pt, iova + o, phys + o, write);
        if (rc != 0) {
            for (u64 u = 0; u < o; u += TWEAK_PAGE_SIZE) {
                iopt_unmap(&d->pt, iova + u, 0);
            }
            return rc;
        }
    }
    /* New entries need no invalidation (non-present entries are not
     * cached), but a device may have cached the earlier absence: flush. */
    if (d->devices) {
        inv_domain(d->id);
        sync_cmds();
    }
    return 0;
}

int iommu_unmap(IommuDomain *d, u64 iova, u64 len) {
    if (!d || !d->used || ((iova | len) & 0xFFF)) {
        return -1;
    }
    int bad = 0;
    for (u64 o = 0; o < len; o += TWEAK_PAGE_SIZE) {
        bad |= iopt_unmap(&d->pt, iova + o, 0) != 0;
    }
    /* After this returns the device can no longer reach the pages. */
    inv_domain(d->id);
    sync_cmds();
    return bad ? -1 : 0;
}

int iommu_lookup(IommuDomain *d, u64 iova, u64 *phys_out) {
    return d && d->used ? iopt_lookup(&d->pt, iova, phys_out, 0) : -1;
}

int iommu_attach(IommuDomain *d, u16 bdf) {
    if (!g_on || !d || !d->used) {
        return -1;
    }
    dte_write(bdf, DTE_V | DTE_TV | ((u64)IOPT_LEVELS << DTE_MODE_SHIFT) | d->pt.root | DTE_IR | DTE_IW, d->id);
    d->devices++;
    inv_dte(bdf);
    inv_domain(d->id);
    return sync_cmds();
}

int iommu_block(u16 bdf) {
    if (!g_on) {
        return -1;
    }
    u16 old = (u16)g_devtab[(u64)bdf * 4 + 1];
    dte_write(bdf, DTE_V | DTE_TV, 0);
    inv_dte(bdf);
    if (old && old <= MAX_DOMAINS && g_dom[old - 1].used) {
        if (g_dom[old - 1].devices) {
            g_dom[old - 1].devices--;
        }
        inv_domain(old);
    }
    return sync_cmds();
}

void iommu_domain_free(IommuDomain *d) {
    if (!d || !d->used) {
        return;
    }
    /* Callers block every attached function first. */
    inv_domain(d->id);
    sync_cmds();
    iopt_destroy(&d->pt);
    d->used = 0;
}

int iommu_self_test(void) {
    IommuDomain *d = iommu_domain_new();
    if (!d) {
        return -1;
    }
    u64 page = pmm_alloc();
    u64 got = 0;
    int rc = 0;
    if (!page || iommu_map(d, 0x100000, page, 4096, 1) != 0) {
        rc = -2;
    } else if (iommu_lookup(d, 0x100123, &got) != 0 || got != page + 0x123) {
        rc = -3;
    } else if (iommu_unmap(d, 0x100000, 4096) != 0 || iommu_lookup(d, 0x100000, &got) == 0) {
        rc = -4;
    } else if (sync_cmds() != 0) {
        rc = -5;
    }
    iommu_domain_free(d);
    if (page) {
        pmm_free(page);
    }
    iommu_poll_events();
    return rc;
}

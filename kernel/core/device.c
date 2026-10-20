#include "tweak/device.h"
#include "kernel/platform/pc/apic.h"
#include "kernel/platform/pc/delay.h"
#include "tweak/arch.h"
#include "tweak/console.h"
#include "tweak/handle.h"
#include "tweak/iommu.h"
#include "tweak/kobject.h"
#include "tweak/kproc.h"
#include "tweak/layout.h"
#include "tweak/pci.h"
#include "tweak/string.h"
#include "tweak/syscall.h"
#include "tweak/usercopy.h"
#include "tweak/vm.h"
#include "tweak/vmm.h"
#include "tweak/x86.h"

/* A claimed PCI function.
 *
 * Lifetime: one reference per handle and one per register-window mapping
 * (VR_DEVICE regions). The last unref releases the device: interrupts are
 * masked and their vectors freed, bus mastering stops, the function is
 * reset when it supports FLR, the IOMMU blocks it again, and only then are
 * its DMA buffers unpinned and its I/O page tables freed.
 *
 * Concurrency: UP, non-preemptible, interrupts masked in the kernel. The
 * only interrupt-context entry is dev_irq, which reads the vector table
 * and signals an event (as input_push does). SMP needs a device lock
 * ordered after the dispatcher lock and vector-table updates under it. */

#define IOVA_BASE 0x10000000ULL /* 256 MiB: low IOVAs stay unused (null-ish) */
#define MSIX_ENTRY_BYTES 16u

typedef struct {
    Section *s;
    u64 iova;
    u64 bytes;
} DmaBuf;

typedef struct KDevice {
    KObject obj;
    PciFunc *f;
    IommuDomain *dom;
    u64 next_iova;
    u64 msix; /* kernel mapping of the MSI-X table, 0 without MSI-X */
    DmaBuf dma[DEVICE_DMA_MAX];
    KEvent *ev[DEVICE_IRQ_MAX];
    u8 vec[DEVICE_IRQ_MAX];
    u8 msi_on;
    u8 msix_on;
} KDevice;

static KDevice g_dev[DEVICE_CAP];
static struct {
    KDevice *d;
    u8 idx;
} g_vec[256];
static u64 g_msix_map[PCI_MAX_FUNCS]; /* table mappings are kept: MMIO window is never freed */
static u32 g_irqs;

/* ---- interrupts ------------------------------------------------------------ */

static void dev_irq(u8 vector) {
    KDevice *d = g_vec[vector].d;
    if (d) {
        KEvent *e = d->ev[g_vec[vector].idx];
        if (e) {
            event_set(e);
        }
    }
    g_irqs++;
    lapic_eoi();
}

static int vec_alloc(KDevice *d, u8 idx) {
    for (u32 v = DEVICE_VEC_FIRST; v <= DEVICE_VEC_LAST; v++) {
        if (!g_vec[v].d) {
            g_vec[v].d = d;
            g_vec[v].idx = idx;
            return (int)v;
        }
    }
    return -1;
}

static void msix_mask(KDevice *d, u32 idx, int masked) {
    u64 ctl = d->msix + (u64)idx * MSIX_ENTRY_BYTES + 12;
    u32 v = mmio_read32(ctl);
    mmio_write32(ctl, masked ? (v | 1u) : (v & ~1u));
}

static void msix_program(KDevice *d, u32 idx, u8 vector) {
    u64 addr;
    u32 data;
    apic_msi_message(vector, &addr, &data);
    u64 e = d->msix + (u64)idx * MSIX_ENTRY_BYTES;
    msix_mask(d, idx, 1);
    mmio_write32(e + 0, (u32)addr);
    mmio_write32(e + 4, (u32)(addr >> 32));
    mmio_write32(e + 8, data);
    msix_mask(d, idx, 0);
}

static void msi_program(KDevice *d, u8 vector) {
    PciFunc *f = d->f;
    u64 addr;
    u32 data;
    apic_msi_message(vector, &addr, &data);
    u16 ctl = pci_read16(f, (u16)(f->cap_msi + 2));
    pci_write32(f, (u16)(f->cap_msi + 4), (u32)addr);
    if (ctl & (1u << 7)) {
        pci_write32(f, (u16)(f->cap_msi + 8), (u32)(addr >> 32));
        pci_write16(f, (u16)(f->cap_msi + 12), (u16)data);
    } else {
        pci_write16(f, (u16)(f->cap_msi + 8), (u16)data);
    }
    pci_write16(f, (u16)(f->cap_msi + 2), (u16)((ctl & ~(7u << 4)) | 1u));
}

static void irq_unbind(KDevice *d, u32 idx) {
    if (!d->ev[idx]) {
        return;
    }
    if (d->msix_on) {
        msix_mask(d, idx, 1);
    } else if (d->msi_on) {
        u16 ctl = pci_read16(d->f, (u16)(d->f->cap_msi + 2));
        pci_write16(d->f, (u16)(d->f->cap_msi + 2), (u16)(ctl & ~1u));
        d->msi_on = 0;
    }
    g_vec[d->vec[idx]].d = 0;
    kobj_unref(&d->ev[idx]->obj);
    d->ev[idx] = 0;
    d->vec[idx] = 0;
}

static void irq_reprogram(KDevice *d) {
    for (u32 i = 0; i < DEVICE_IRQ_MAX; i++) {
        if (!d->ev[i]) {
            continue;
        }
        if (d->f->cap_msix) {
            msix_program(d, i, d->vec[i]);
        } else {
            msi_program(d, d->vec[i]);
        }
    }
    if (d->msix_on) {
        u16 ctl = pci_read16(d->f, (u16)(d->f->cap_msix + 2));
        pci_write16(d->f, (u16)(d->f->cap_msix + 2), (u16)((ctl | 0x8000u) & ~0x4000u));
    }
}

/* ---- reset ------------------------------------------------------------------- */

/* Function-level reset with the header saved and restored around it (FLR
 * clears BARs and the command register). 0 done, -1 not supported. */
static int flr(PciFunc *f) {
    if (!f->cap_pcie || (pci_read32(f, (u16)(f->cap_pcie + 4)) & (1u << 28)) == 0) {
        return -1;
    }
    u32 hdr[16];
    for (u32 i = 0; i < 16; i++) {
        hdr[i] = pci_read32(f, (u16)(i * 4));
    }
    u16 dctl = pci_read16(f, (u16)(f->cap_pcie + 8));
    pci_write16(f, (u16)(f->cap_pcie + 8), (u16)(dctl | 0x8000u));
    udelay(100000);
    for (u32 spin = 0; pci_read16(f, 0) == 0xFFFF && spin < 100; spin++) {
        udelay(10000);
    }
    for (u32 i = 4; i < 10; i++) {
        pci_write32(f, (u16)(i * 4), hdr[i]);
    }
    pci_write32(f, 0x0C, hdr[3]);
    pci_write32(f, 0x3C, hdr[15]);
    pci_write16(f, 0x04, (u16)hdr[1]);
    return 0;
}

/* ---- lifetime ------------------------------------------------------------------ */

static void device_release(KObject *o) {
    KDevice *d = (KDevice *)o;
    PciFunc *f = d->f;
    for (u32 i = 0; i < DEVICE_IRQ_MAX; i++) {
        irq_unbind(d, i);
    }
    if (f->cap_msix) {
        u16 ctl = pci_read16(f, (u16)(f->cap_msix + 2));
        pci_write16(f, (u16)(f->cap_msix + 2), (u16)(ctl & ~0x8000u));
    }
    /* Stop DMA first, then reset, then close the IOMMU door. */
    u16 cmd = pci_read16(f, 0x04);
    pci_write16(f, 0x04, (u16)(cmd & ~(PCI_CMD_MASTER | PCI_CMD_MEM | PCI_CMD_IO)));
    int reset = flr(f) == 0;
    if (reset) {
        pci_write16(f, 0x04, (u16)(pci_read16(f, 0x04) & ~(PCI_CMD_MASTER | PCI_CMD_MEM | PCI_CMD_IO)));
    }
    iommu_block(pci_bdf(f));
    u32 bufs = 0;
    for (u32 i = 0; i < DEVICE_DMA_MAX; i++) {
        if (d->dma[i].s) {
            kobj_unref(&d->dma[i].s->obj);
            d->dma[i].s = 0;
            bufs++;
        }
    }
    iommu_domain_free(d->dom);
    d->dom = 0;
    f->claimed = 0;
    iommu_poll_events();
    klog("device: released %x:%x.%u%s dma-buffers=%u faults=%u\n", (unsigned)f->bus, (unsigned)f->dev,
         (unsigned)f->fn, reset ? " (flr)" : "", (unsigned)bufs, (unsigned)iommu_faults(pci_bdf(f)));
    d->f = 0;
}

static const KObjectOps g_device_ops = {device_release, 0, 0};

void device_init(void) {
    for (u32 v = DEVICE_VEC_FIRST; v <= DEVICE_VEC_LAST; v++) {
        arch_irq_install((u8)v, dev_irq);
    }
}

u32 device_live_count(void) {
    u32 n = 0;
    for (u32 i = 0; i < DEVICE_CAP; i++) {
        n += g_dev[i].obj.refs != 0;
    }
    for (u32 v = 0; v < 256; v++) {
        n += g_vec[v].d != 0;
    }
    return n;
}

/* ---- syscalls --------------------------------------------------------------------- */

static int lookup_dev(struct Process *p, i64 id, u32 rights, KDevice **out) {
    HandleEnt e;
    int rc = handle_lookup_rights(&p->handles, id, HANDLE_DEVICE, rights, &e);
    if (rc) {
        return rc == -2 ? -TWEAK_ERR_PERM : -TWEAK_ERR_BADH;
    }
    *out = (KDevice *)e.obj;
    return 0;
}

static int claimable(const PciFunc *f) {
    /* Endpoints only; never bridges, host bridges or the IOMMU itself. */
    return f->header == 0 && f->class_code != 0x06 && !(f->class_code == 0x08 && f->subclass == 0x06);
}

static void fill_info(const PciFunc *f, TweakDeviceInfo *o) {
    tweak_memset(o, 0, sizeof(*o));
    o->address = ((u32)f->seg << 16) | pci_bdf(f);
    o->vendor = f->vendor;
    o->device = f->device;
    o->class_code = f->class_code;
    o->subclass = f->subclass;
    o->prog_if = f->prog_if;
    o->revision = f->revision;
    o->msix_count = f->cap_msix ? f->msix_count : 0;
    o->msi = f->cap_msi != 0;
    o->claimed = f->claimed || !claimable(f);
    o->config_size = pci_config_size(f);
    o->bar_count = f->bar_count;
    for (u32 i = 0; i < f->bar_count; i++) {
        o->bar[i].size = f->bar[i].size;
        o->bar[i].index = f->bar[i].index;
        o->bar[i].flags = f->bar[i].kind | (f->bar[i].prefetch ? TWEAK_BAR_PREFETCH : 0);
    }
}

static i64 sys_list(struct Process *p, u64 user, u64 max) {
    u32 n = pci_count();
    for (u32 i = 0; i < n && i < max; i++) {
        TweakDeviceInfo info;
        fill_info(pci_at(i), &info);
        if (copy_to_user(p->cr3, user + (u64)i * sizeof(info), &info, sizeof(info)) != 0) {
            return -TWEAK_ERR_FAULT;
        }
    }
    return n;
}

static i64 sys_claim(struct Process *p, u64 address) {
    if (!iommu_present()) {
        return -TWEAK_ERR_STATE; /* without an IOMMU a driver could DMA anywhere */
    }
    if (address >> 32) {
        return -TWEAK_ERR_INVAL;
    }
    PciFunc *f = pci_find((u16)(address >> 16), (u8)(address >> 8), (u8)((address >> 3) & 31), (u8)(address & 7));
    if (!f) {
        return -TWEAK_ERR_INVAL;
    }
    if (f->claimed || !claimable(f)) {
        return -TWEAK_ERR_STATE;
    }
    if (handle_reserve(&p->handles, 1) != 0) {
        return -TWEAK_ERR_NOMEM;
    }
    KDevice *d = 0;
    for (u32 i = 0; i < DEVICE_CAP && !d; i++) {
        if (g_dev[i].obj.refs == 0) {
            d = &g_dev[i];
        }
    }
    if (!d) {
        return -TWEAK_ERR_NOMEM;
    }
    tweak_memset(d, 0, sizeof(*d));
    d->dom = iommu_domain_new();
    if (!d->dom) {
        return -TWEAK_ERR_NOMEM;
    }
    u64 msix = 0;
    if (f->cap_msix) {
        u32 idx = (u32)(f - pci_at(0));
        msix = g_msix_map[idx];
        if (!msix) {
            const PciBar *tb = 0;
            for (u32 i = 0; i < f->bar_count; i++) {
                if (f->bar[i].index == f->msix_table_bar && f->bar[i].kind != PCI_BAR_IO) {
                    tb = &f->bar[i];
                }
            }
            if (tb) {
                msix = vmm_map_mmio(tb->base + f->msix_table_off, (u64)f->msix_count * MSIX_ENTRY_BYTES, TWEAK_VMM_UC);
                g_msix_map[idx] = msix;
            }
        }
        if (!msix) {
            iommu_domain_free(d->dom);
            return -TWEAK_ERR_NOMEM;
        }
    }
    kobj_init(&d->obj, KOBJ_DEVICE, &g_device_ops, KOBJ_REF_MAX);
    d->f = f;
    d->msix = msix;
    d->next_iova = IOVA_BASE;
    /* Quiet the function, move it into its domain, then let it master. */
    u16 cmd = pci_read16(f, 0x04);
    pci_write16(f, 0x04, (u16)(cmd & ~PCI_CMD_MASTER));
    if (f->cap_msix) {
        u16 ctl = pci_read16(f, (u16)(f->cap_msix + 2));
        pci_write16(f, (u16)(f->cap_msix + 2), (u16)(ctl & ~0x8000u));
        for (u32 i = 0; i < f->msix_count; i++) {
            msix_mask(d, i, 1);
        }
    }
    if (iommu_attach(d->dom, pci_bdf(f)) != 0) {
        iommu_domain_free(d->dom);
        d->obj.refs = 0;
        return -TWEAK_ERR_STATE;
    }
    f->claimed = 1;
    pci_write16(f, 0x04, (u16)(cmd | PCI_CMD_MEM | PCI_CMD_MASTER | PCI_CMD_INTX_OFF));
    klog("device: claimed %x:%x.%u %x:%x by pid=%u domain=%u\n", (unsigned)f->bus, (unsigned)f->dev,
         (unsigned)f->fn, (unsigned)f->vendor, (unsigned)f->device, (unsigned)p->pid,
         (unsigned)iommu_domain_id(d->dom));
    i64 id = handle_install(&p->handles, HANDLE_DEVICE, 0, 0, &d->obj,
                            HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE | HANDLE_RIGHT_MANAGE | HANDLE_RIGHT_QUERY);
    if (id < 0) {
        kobj_unref(&d->obj);
        return -TWEAK_ERR_NOMEM;
    }
    return id;
}

static int overlaps(u32 off, u32 len, u32 cap, u32 cap_len) {
    return cap && off < cap + cap_len && cap < off + len;
}

static i64 sys_config(struct Process *p, i64 id, u64 off, u64 mode, u64 value) {
    KDevice *d;
    int write = (mode & TWEAK_CONFIG_WRITE) != 0;
    int rc = lookup_dev(p, id, write ? HANDLE_RIGHT_WRITE : HANDLE_RIGHT_READ, &d);
    if (rc) {
        return rc;
    }
    u32 w = (u32)(mode & 0xFF);
    PciFunc *f = d->f;
    if ((mode & ~(u64)(TWEAK_CONFIG_WRITE | 0xFF)) || (w != 1 && w != 2 && w != 4) || (off & (w - 1)) ||
        off + w > pci_config_size(f)) {
        return -TWEAK_ERR_INVAL;
    }
    u16 o = (u16)off;
    u32 shift = (o & 3) * 8;
    u32 mask = w == 4 ? 0xFFFFFFFFu : ((1u << (w * 8)) - 1);
    if (!write) {
        return (pci_read32(f, (u16)(o & ~3u)) >> shift) & mask;
    }
    /* Writes: the command register (filtered), status (write-1-to-clear),
     * cache line / latency, and device-specific space outside MSI/MSI-X. */
    u32 v = (u32)value & mask;
    if (o >= 0x04 && o < 0x08) {
        u32 cur = pci_read32(f, 0x04);
        u32 merged = (cur & ~(mask << shift)) | (v << shift);
        u16 cmd = (u16)merged & (PCI_CMD_IO | PCI_CMD_MEM | PCI_CMD_MASTER | 0x0040u | 0x0100u | PCI_CMD_INTX_OFF);
        u16 status = (u16)(merged >> 16);
        if (shift + w * 8 <= 16) {
            status = 0; /* status untouched: writing 0 clears nothing */
        }
        pci_write32(f, 0x04, cmd | ((u32)status << 16));
        return 0;
    }
    if (o >= 0x0C && o + w <= 0x0E) {
        u32 cur = pci_read32(f, 0x0C);
        pci_write32(f, 0x0C, (cur & ~(mask << shift)) | (v << shift));
        return 0;
    }
    if (o < 0x40 || overlaps(o, w, f->cap_msi, 24) || overlaps(o, w, f->cap_msix, 12)) {
        return -TWEAK_ERR_PERM;
    }
    u32 cur = pci_read32(f, (u16)(o & ~3u));
    pci_write32(f, (u16)(o & ~3u), (cur & ~(mask << shift)) | (v << shift));
    return 0;
}

static i64 sys_map_region(struct Process *p, i64 id, u64 bar_index, u64 flags, u64 outp) {
    KDevice *d;
    int rc = lookup_dev(p, id, HANDLE_RIGHT_WRITE, &d);
    if (rc) {
        return rc;
    }
    if (flags & ~(u64)TWEAK_MAP_WC) {
        return -TWEAK_ERR_INVAL;
    }
    PciFunc *f = d->f;
    const PciBar *b = 0;
    for (u32 i = 0; i < f->bar_count; i++) {
        if (f->bar[i].index == bar_index) {
            b = &f->bar[i];
        }
    }
    if (!b || b->kind == PCI_BAR_IO || b->size < TWEAK_PAGE_SIZE || (b->base & (TWEAK_PAGE_SIZE - 1))) {
        return -TWEAK_ERR_INVAL;
    }
    if ((flags & TWEAK_MAP_WC) && !b->prefetch) {
        return -TWEAK_ERR_INVAL;
    }
    u64 holes[4];
    u32 nholes = 0;
    if (f->cap_msix && f->msix_table_bar == b->index) {
        holes[2 * nholes] = f->msix_table_off;
        holes[2 * nholes + 1] = (u64)f->msix_count * MSIX_ENTRY_BYTES;
        nholes++;
    }
    if (f->cap_msix && f->msix_pba_bar == b->index) {
        holes[2 * nholes] = f->msix_pba_off;
        holes[2 * nholes + 1] = ((u64)f->msix_count + 63) / 64 * 8;
        nholes++;
    }
    u64 va = 0;
    rc = vm_map_device_ex(&p->vm, &d->obj, b->base, b->size, (flags & TWEAK_MAP_WC) ? TWEAK_VMM_WC : TWEAK_VMM_UC,
                          holes, nholes, &va);
    if (rc) {
        return rc;
    }
    TweakRegionInfo info = {va, b->size};
    if (copy_to_user(p->cr3, outp, &info, sizeof(info)) != 0) {
        vm_unmap_section(&p->vm, va);
        return -TWEAK_ERR_FAULT;
    }
    return 0;
}

static i64 sys_irq(struct Process *p, i64 id, u64 idx, i64 event) {
    KDevice *d;
    int rc = lookup_dev(p, id, HANDLE_RIGHT_MANAGE, &d);
    if (rc) {
        return rc;
    }
    PciFunc *f = d->f;
    u32 limit = f->cap_msix ? f->msix_count : (f->cap_msi ? 1u : 0u);
    if (limit > DEVICE_IRQ_MAX) {
        limit = DEVICE_IRQ_MAX;
    }
    if (idx >= limit || !apic_active()) {
        return -TWEAK_ERR_INVAL;
    }
    if (event == 0) {
        irq_unbind(d, (u32)idx);
        return 0;
    }
    HandleEnt e;
    rc = handle_lookup_rights(&p->handles, event, HANDLE_EVENT, HANDLE_RIGHT_SIGNAL, &e);
    if (rc) {
        return rc == -2 ? -TWEAK_ERR_PERM : -TWEAK_ERR_BADH;
    }
    KEvent *ev = (KEvent *)e.obj;
    if (kobj_ref(&ev->obj) != 0) {
        return -TWEAK_ERR_NOMEM;
    }
    irq_unbind(d, (u32)idx);
    int v = vec_alloc(d, (u8)idx);
    if (v < 0) {
        kobj_unref(&ev->obj);
        return -TWEAK_ERR_NOMEM;
    }
    d->ev[idx] = ev;
    d->vec[idx] = (u8)v;
    if (f->cap_msix) {
        msix_program(d, (u32)idx, (u8)v);
        if (!d->msix_on) {
            u16 ctl = pci_read16(f, (u16)(f->cap_msix + 2));
            pci_write16(f, (u16)(f->cap_msix + 2), (u16)((ctl | 0x8000u) & ~0x4000u));
            d->msix_on = 1;
        }
    } else {
        msi_program(d, (u8)v);
        d->msi_on = 1;
    }
    return v;
}

static i64 sys_dma_alloc(struct Process *p, i64 id, u64 bytes, u64 flags, u64 outp) {
    KDevice *d;
    int rc = lookup_dev(p, id, HANDLE_RIGHT_WRITE, &d);
    if (rc) {
        return rc;
    }
    if (bytes == 0 || bytes > SECTION_MAX_BYTES || (flags & ~(u64)TWEAK_DMA_DEVICE_READONLY)) {
        return -TWEAK_ERR_INVAL;
    }
    DmaBuf *slot = 0;
    for (u32 i = 0; i < DEVICE_DMA_MAX && !slot; i++) {
        if (!d->dma[i].s) {
            slot = &d->dma[i];
        }
    }
    if (!slot) {
        return -TWEAK_ERR_NOMEM;
    }
    int err = 0;
    Section *s = section_create(bytes, 0, &err);
    if (!s) {
        return err;
    }
    u64 size = (u64)s->pages * TWEAK_PAGE_SIZE;
    u64 va = 0;
    rc = vm_map_section(&p->vm, s, 0, TWEAK_PROT_READ | TWEAK_PROT_WRITE, 0, size, &va);
    if (rc) {
        kobj_unref(&s->obj);
        return rc;
    }
    u64 iova = d->next_iova;
    int write = (flags & TWEAK_DMA_DEVICE_READONLY) == 0;
    u32 done = 0;
    for (; done < s->pages; done++) {
        if (iommu_map(d->dom, iova + (u64)done * TWEAK_PAGE_SIZE, s->frames[done], TWEAK_PAGE_SIZE, write) != 0) {
            break;
        }
    }
    if (done != s->pages) {
        if (done) {
            iommu_unmap(d->dom, iova, (u64)done * TWEAK_PAGE_SIZE);
        }
        vm_unmap_section(&p->vm, va);
        kobj_unref(&s->obj);
        return -TWEAK_ERR_NOMEM;
    }
    TweakDmaInfo info = {va, iova, size};
    if (copy_to_user(p->cr3, outp, &info, sizeof(info)) != 0) {
        iommu_unmap(d->dom, iova, size);
        vm_unmap_section(&p->vm, va);
        kobj_unref(&s->obj);
        return -TWEAK_ERR_FAULT;
    }
    slot->s = s;
    slot->iova = iova;
    slot->bytes = size;
    d->next_iova = iova + size + TWEAK_PAGE_SIZE; /* unmapped guard page between buffers */
    return 0;
}

static i64 sys_dma_free(struct Process *p, i64 id, u64 iova) {
    KDevice *d;
    int rc = lookup_dev(p, id, HANDLE_RIGHT_WRITE, &d);
    if (rc) {
        return rc;
    }
    for (u32 i = 0; i < DEVICE_DMA_MAX; i++) {
        DmaBuf *b = &d->dma[i];
        if (b->s && b->iova == iova) {
            iommu_unmap(d->dom, b->iova, b->bytes);
            kobj_unref(&b->s->obj);
            b->s = 0;
            return 0;
        }
    }
    return -TWEAK_ERR_INVAL;
}

static i64 sys_reset(struct Process *p, i64 id) {
    KDevice *d;
    int rc = lookup_dev(p, id, HANDLE_RIGHT_MANAGE, &d);
    if (rc) {
        return rc;
    }
    if (flr(d->f) != 0) {
        return -TWEAK_ERR_NOSYS;
    }
    pci_write16(d->f, 0x04, (u16)(pci_read16(d->f, 0x04) | PCI_CMD_MEM | PCI_CMD_MASTER | PCI_CMD_INTX_OFF));
    irq_reprogram(d);
    return 0;
}

i64 device_syscall(struct Process *p, u64 num, u64 a0, u64 a1, u64 a2, u64 a3) {
    switch (num) {
    case TWEAK_SYS_DEVICE_LIST:
        return sys_list(p, a0, a1);
    case TWEAK_SYS_DEVICE_CLAIM:
        return sys_claim(p, a0);
    case TWEAK_SYS_DEVICE_CONFIG:
        return sys_config(p, (i64)a0, a1, a2, a3);
    case TWEAK_SYS_DEVICE_MAP_REGION:
        return sys_map_region(p, (i64)a0, a1, a2, a3);
    case TWEAK_SYS_DEVICE_IRQ:
        return sys_irq(p, (i64)a0, a1, (i64)a2);
    case TWEAK_SYS_DMA_ALLOC:
        return sys_dma_alloc(p, (i64)a0, a1, a2, a3);
    case TWEAK_SYS_DMA_FREE:
        return sys_dma_free(p, (i64)a0, a1);
    case TWEAK_SYS_DEVICE_RESET:
        return sys_reset(p, (i64)a0);
    default:
        return -TWEAK_ERR_NOSYS;
    }
}

#include "tweak/pci.h"
#include "tweak/acpi.h"
#include "tweak/console.h"
#include "tweak/layout.h"
#include "tweak/string.h"
#include "tweak/vmm.h"
#include "tweak/x86.h"

#define MAX_SEGS 4u

typedef struct {
    u64 virt; /* ECAM of start_bus */
    u16 seg;
    u8 start;
    u8 end;
} Ecam;

static Ecam g_ecam[MAX_SEGS];
static u32 g_ecam_count;
static PciFunc g_funcs[PCI_MAX_FUNCS];
static u32 g_count;

/* ---- names ------------------------------------------------------------- */

const char *pci_class_name(u8 c, u8 s) {
    switch (c) {
    case 0x01:
        return s == 0x08 ? "nvme" : s == 0x06 ? "sata" : s == 0x01 ? "ide" : "storage";
    case 0x02:
        return s == 0x80 ? "network-other" : "ethernet";
    case 0x03:
        return s == 0x00 ? "vga" : s == 0x02 ? "3d" : "display";
    case 0x04:
        return s == 0x03 ? "hda" : "multimedia";
    case 0x05:
        return "memory";
    case 0x06:
        return s == 0x00 ? "host-bridge" : s == 0x01 ? "isa-bridge" : s == 0x04 ? "pci-bridge" : "bridge";
    case 0x07:
        return "comm";
    case 0x08:
        return s == 0x06 ? "iommu" : "system";
    case 0x0C:
        return s == 0x03 ? "usb" : s == 0x05 ? "smbus" : "serial-bus";
    case 0x0D:
        return "wireless";
    case 0x10:
        return "crypto";
    case 0x11:
        return "signal";
    case 0x12:
        return "accelerator";
    default:
        return "other";
    }
}

/* ---- config access -------------------------------------------------------- */

static u64 ecam_addr(u16 seg, u8 bus, u8 dev, u8 fn, u16 off) {
    for (u32 i = 0; i < g_ecam_count; i++) {
        const Ecam *e = &g_ecam[i];
        if (e->seg == seg && bus >= e->start && bus <= e->end) {
            return e->virt + ((u64)(bus - e->start) << 20) + ((u64)dev << 15) + ((u64)fn << 12) + off;
        }
    }
    return 0;
}

static u32 raw_read32(u16 seg, u8 bus, u8 dev, u8 fn, u16 off) {
    u64 a = ecam_addr(seg, bus, dev, fn, off & ~3u);
    if (a) {
        return mmio_read32(a);
    }
    if (seg != 0 || off >= 256) {
        return 0xFFFFFFFFu;
    }
    x86_outl(0xCF8, 0x80000000u | ((u32)bus << 16) | ((u32)dev << 11) | ((u32)fn << 8) | (off & 0xFC));
    return x86_inl(0xCFC);
}

static void raw_write32(u16 seg, u8 bus, u8 dev, u8 fn, u16 off, u32 v) {
    u64 a = ecam_addr(seg, bus, dev, fn, off & ~3u);
    if (a) {
        mmio_write32(a, v);
        return;
    }
    if (seg != 0 || off >= 256) {
        return;
    }
    x86_outl(0xCF8, 0x80000000u | ((u32)bus << 16) | ((u32)dev << 11) | ((u32)fn << 8) | (off & 0xFC));
    x86_outl(0xCFC, v);
}

u32 pci_read32(const PciFunc *f, u16 off) {
    return raw_read32(f->seg, f->bus, f->dev, f->fn, off);
}

u16 pci_read16(const PciFunc *f, u16 off) {
    return (u16)(pci_read32(f, off & ~3u) >> ((off & 2) * 8));
}

u8 pci_read8(const PciFunc *f, u16 off) {
    return (u8)(pci_read32(f, off & ~3u) >> ((off & 3) * 8));
}

void pci_write32(const PciFunc *f, u16 off, u32 v) {
    raw_write32(f->seg, f->bus, f->dev, f->fn, off, v);
}

void pci_write16(const PciFunc *f, u16 off, u16 v) {
    u32 w = pci_read32(f, off & ~3u);
    u32 shift = (off & 2) * 8;
    w = (w & ~(0xFFFFu << shift)) | ((u32)v << shift);
    pci_write32(f, off & ~3u, w);
}

u32 pci_config_size(const PciFunc *f) {
    return ecam_addr(f->seg, f->bus, f->dev, f->fn, 0) ? 4096u : 256u;
}

/* ---- discovery ----------------------------------------------------------- */

static void size_bars(PciFunc *f) {
    u32 n = f->header == 0 ? 6 : f->header == 1 ? 2 : 0;
    u16 cmd = pci_read16(f, 0x04);
    pci_write16(f, 0x04, (u16)(cmd & ~(PCI_CMD_IO | PCI_CMD_MEM)));
    for (u32 i = 0; i < n && f->bar_count < PCI_MAX_BARS;) {
        u16 off = (u16)(0x10 + i * 4);
        u32 lo = pci_read32(f, off);
        u32 hi = 0;
        int is64 = (lo & 1) == 0 && ((lo >> 1) & 3) == 2 && i + 1 < n;
        if (is64) {
            hi = pci_read32(f, (u16)(off + 4));
        }
        pci_write32(f, off, 0xFFFFFFFFu);
        u32 slo = pci_read32(f, off);
        pci_write32(f, off, lo);
        u32 shi = 0;
        if (is64) {
            pci_write32(f, (u16)(off + 4), 0xFFFFFFFFu);
            shi = pci_read32(f, (u16)(off + 4));
            pci_write32(f, (u16)(off + 4), hi);
        }
        PciBar b;
        int used = pci_bar_decode(lo, hi, slo, shi, &b);
        if (used && b.size) {
            b.index = (u8)i;
            f->bar[f->bar_count++] = b;
        }
        i += is64 ? 2 : 1;
    }
    pci_write16(f, 0x04, cmd);
}

static void walk_caps(PciFunc *f) {
    if ((pci_read16(f, 0x06) & (1u << 4)) == 0) {
        return;
    }
    u8 p = pci_read8(f, f->header == 2 ? 0x14 : 0x34) & ~3u;
    for (u32 guard = 0; p >= 0x40 && guard < 48; guard++) {
        u8 id = pci_read8(f, p);
        switch (id) {
        case 0x01:
            f->cap_pm = p;
            break;
        case 0x05:
            f->cap_msi = p;
            break;
        case 0x10:
            f->cap_pcie = p;
            break;
        case 0x11: {
            f->cap_msix = p;
            f->msix_count = (u16)((pci_read16(f, (u16)(p + 2)) & 0x7FF) + 1);
            u32 t = pci_read32(f, (u16)(p + 4));
            u32 b = pci_read32(f, (u16)(p + 8));
            f->msix_table_bar = (u8)(t & 7);
            f->msix_table_off = t & ~7u;
            f->msix_pba_bar = (u8)(b & 7);
            f->msix_pba_off = b & ~7u;
            break;
        }
        default:
            break;
        }
        p = pci_read8(f, (u16)(p + 1)) & ~3u;
    }
    if (!f->cap_pcie || pci_config_size(f) < 4096) {
        return;
    }
    u16 e = 0x100;
    for (u32 guard = 0; e >= 0x100 && guard < 64; guard++) {
        u32 h = pci_read32(f, e);
        if (h == 0 || h == 0xFFFFFFFFu) {
            break;
        }
        f->ext_caps++;
        switch (h & 0xFFFF) {
        case 0x000D:
            f->cap_acs = e;
            break;
        case 0x000F:
            f->cap_ats = e;
            break;
        case 0x001B:
            f->cap_pasid = e;
            break;
        default:
            break;
        }
        e = (u16)((h >> 20) & 0xFFC);
    }
}

static void add(u16 seg, u8 bus, u8 dev, u8 fn) {
    if (g_count >= PCI_MAX_FUNCS) {
        return;
    }
    PciFunc *f = &g_funcs[g_count];
    tweak_memset(f, 0, sizeof(*f));
    f->seg = seg;
    f->bus = bus;
    f->dev = dev;
    f->fn = fn;
    u32 id = pci_read32(f, 0);
    f->vendor = (u16)id;
    f->device = (u16)(id >> 16);
    u32 cls = pci_read32(f, 0x08);
    f->revision = (u8)cls;
    f->prog_if = (u8)(cls >> 8);
    f->subclass = (u8)(cls >> 16);
    f->class_code = (u8)(cls >> 24);
    f->header = pci_read8(f, 0x0E) & 0x7F;
    u32 irq = pci_read32(f, 0x3C);
    f->irq_line = (u8)irq;
    f->irq_pin = (u8)(irq >> 8);
    size_bars(f);
    walk_caps(f);
    g_count++;
}

static void scan(u16 seg, u8 start, u8 end) {
    for (u32 bus = start; bus <= end; bus++) {
        for (u8 dev = 0; dev < 32; dev++) {
            if ((u16)raw_read32(seg, (u8)bus, dev, 0, 0) == 0xFFFF) {
                continue;
            }
            u8 hdr = (u8)(raw_read32(seg, (u8)bus, dev, 0, 0x0C) >> 16);
            u8 fns = (hdr & 0x80) ? 8 : 1;
            for (u8 fn = 0; fn < fns; fn++) {
                if ((u16)raw_read32(seg, (u8)bus, dev, fn, 0) != 0xFFFF) {
                    add(seg, (u8)bus, dev, fn);
                }
            }
        }
    }
}

static void log_func(const PciFunc *f) {
    klog("pci: %x:%x.%u %x:%x %s class=%x.%x.%x%s%s%s%s\n", (unsigned)f->bus, (unsigned)f->dev, (unsigned)f->fn,
         (unsigned)f->vendor, (unsigned)f->device, pci_class_name(f->class_code, f->subclass), (unsigned)f->class_code,
         (unsigned)f->subclass, (unsigned)f->prog_if, f->cap_pcie ? " pcie" : "", f->cap_msi ? " msi" : "",
         f->cap_msix ? " msix" : "", f->cap_ats ? " ats" : "");
    for (u32 i = 0; i < f->bar_count; i++) {
        const PciBar *b = &f->bar[i];
        klog("pci:   bar%u %s%s base=%p size=%p\n", (unsigned)b->index,
             b->kind == PCI_BAR_IO ? "io" : b->kind == PCI_BAR_MEM64 ? "mem64" : "mem32", b->prefetch ? " pref" : "",
             (void *)b->base, (void *)b->size);
    }
    if (f->cap_msix) {
        klog("pci:   msix vectors=%u table=bar%u+%x pba=bar%u+%x\n", (unsigned)f->msix_count,
             (unsigned)f->msix_table_bar, (unsigned)f->msix_table_off, (unsigned)f->msix_pba_bar,
             (unsigned)f->msix_pba_off);
    }
}

int pci_init(void) {
    g_count = 0;
    g_ecam_count = 0;
    const AcpiHeader *mcfg = acpi_find("MCFG", 0);
    if (mcfg && mcfg->length >= 44) {
        const u8 *p = (const u8 *)mcfg + 44;
        u32 n = (mcfg->length - 44) / 16;
        for (u32 i = 0; i < n && g_ecam_count < MAX_SEGS; i++) {
            u64 base = *(const u64 *)(p + i * 16);
            u16 seg = *(const u16 *)(p + i * 16 + 8);
            u8 start = p[i * 16 + 10];
            u8 end = p[i * 16 + 11];
            if (end < start) {
                continue;
            }
            u64 bytes = (u64)(end - start + 1) << 20;
            u64 v = vmm_map_mmio(base + ((u64)start << 20), bytes, TWEAK_VMM_UC);
            if (!v) {
                klog("pci: cannot map ECAM %p\n", (void *)base);
                continue;
            }
            g_ecam[g_ecam_count++] = (Ecam){v, seg, start, end};
            klog("pci: ecam seg=%u bus=%u-%u at %p\n", (unsigned)seg, (unsigned)start, (unsigned)end,
                 (void *)(base + ((u64)start << 20)));
        }
    }
    if (g_ecam_count) {
        for (u32 i = 0; i < g_ecam_count; i++) {
            scan(g_ecam[i].seg, g_ecam[i].start, g_ecam[i].end);
        }
    } else {
        klog("pci: no MCFG, legacy config ports\n");
        scan(0, 0, 255);
    }
    for (u32 i = 0; i < g_count; i++) {
        log_func(&g_funcs[i]);
    }
    klog("pci: %u functions via %s\n", (unsigned)g_count, g_ecam_count ? "ecam" : "cf8");
    return g_count ? 0 : -1;
}

u32 pci_count(void) {
    return g_count;
}

PciFunc *pci_at(u32 i) {
    return i < g_count ? &g_funcs[i] : 0;
}

PciFunc *pci_find(u16 seg, u8 bus, u8 dev, u8 fn) {
    for (u32 i = 0; i < g_count; i++) {
        PciFunc *f = &g_funcs[i];
        if (f->seg == seg && f->bus == bus && f->dev == dev && f->fn == fn) {
            return f;
        }
    }
    return 0;
}

PciFunc *pci_find_class(u8 class_code, u8 subclass, u32 index) {
    for (u32 i = 0; i < g_count; i++) {
        if (g_funcs[i].class_code == class_code && g_funcs[i].subclass == subclass && index-- == 0) {
            return &g_funcs[i];
        }
    }
    return 0;
}

u16 pci_bdf(const PciFunc *f) {
    return (u16)(((u16)f->bus << 8) | ((u16)f->dev << 3) | f->fn);
}

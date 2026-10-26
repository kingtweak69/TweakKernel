#include "kernel/platform/pc/pci.h"

#include "tweak/arch.h"

#define CONFIG_ADDRESS 0xCF8u
#define CONFIG_DATA 0xCFCu

static u32 addr(u8 bus, u8 dev, u8 fn, u8 off) {
    return 0x80000000u | ((u32)bus << 16) | ((u32)(dev & 31) << 11) | ((u32)(fn & 7) << 8) | (off & 0xFCu);
}

u32 pci_read32(u8 bus, u8 dev, u8 fn, u8 off) {
    arch_outl(CONFIG_ADDRESS, addr(bus, dev, fn, off));
    return arch_inl(CONFIG_DATA);
}

void pci_write32(u8 bus, u8 dev, u8 fn, u8 off, u32 value) {
    arch_outl(CONFIG_ADDRESS, addr(bus, dev, fn, off));
    arch_outl(CONFIG_DATA, value);
}

void pci_scan(int (*fn)(const PciFunc *f, void *ctx), void *ctx) {
    for (u32 bus = 0; bus < 256; bus++) {
        for (u8 dev = 0; dev < 32; dev++) {
            u32 id0 = pci_read32((u8)bus, dev, 0, 0);
            if ((id0 & 0xFFFF) == 0xFFFF) {
                continue;
            }
            u32 hdr = pci_read32((u8)bus, dev, 0, 0x0C);
            u8 fns = (hdr & 0x00800000u) ? 8 : 1;
            for (u8 f = 0; f < fns; f++) {
                u32 id = pci_read32((u8)bus, dev, f, 0);
                if ((id & 0xFFFF) == 0xFFFF) {
                    continue;
                }
                u32 cls = pci_read32((u8)bus, dev, f, 0x08);
                PciFunc pf = {(u8)bus, dev, f, (u16)id, (u16)(id >> 16), (u8)(cls >> 24), (u8)(cls >> 16),
                              (u8)(cls >> 8)};
                if (fn(&pf, ctx)) {
                    return;
                }
            }
        }
    }
}

u64 pci_bar_mem(const PciFunc *f, u32 bar) {
    if (bar > 5) {
        return 0;
    }
    u8 off = (u8)(0x10 + bar * 4);
    u32 lo = pci_read32(f->bus, f->dev, f->fn, off);
    if (lo & 1) {
        return 0; /* I/O space */
    }
    u64 base = lo & ~0xFull;
    if (((lo >> 1) & 3) == 2 && bar < 5) {
        base |= (u64)pci_read32(f->bus, f->dev, f->fn, (u8)(off + 4)) << 32;
    }
    return base;
}

void pci_enable_dma(const PciFunc *f) {
    u32 cmd = pci_read32(f->bus, f->dev, f->fn, 0x04);
    cmd |= (1u << 1) | (1u << 2) | (1u << 10); /* memory, bus master, INTx disable */
    pci_write32(f->bus, f->dev, f->fn, 0x04, cmd & 0xFFFFu);
}

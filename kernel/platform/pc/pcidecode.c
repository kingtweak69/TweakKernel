#include "tweak/pci.h"
#include "tweak/string.h"

/* BAR decoding, kept free of hardware access so the host tests run it.
 * Returns how many BAR registers the BAR used (0 when unimplemented). */
int pci_bar_decode(u32 orig_lo, u32 orig_hi, u32 sized_lo, u32 sized_hi, PciBar *out) {
    tweak_memset(out, 0, sizeof(*out));
    if (orig_lo & 1) {
        u32 mask = sized_lo & ~3u;
        if (mask == 0) {
            return 0;
        }
        out->kind = PCI_BAR_IO;
        out->base = orig_lo & ~3u;
        /* Upper 16 bits of an I/O BAR may read back as 0: size within 64K. */
        out->size = (u64)((~mask | 0xFFFF0000u) + 1u) & 0xFFFF;
        return 1;
    }
    u32 type = (orig_lo >> 1) & 3;
    out->prefetch = (orig_lo >> 3) & 1;
    if (type == 2) {
        u64 mask = ((u64)sized_hi << 32) | (sized_lo & ~0xFu);
        if (mask == 0) {
            return 0;
        }
        out->kind = PCI_BAR_MEM64;
        out->base = ((u64)orig_hi << 32) | (orig_lo & ~0xFu);
        out->size = ~mask + 1;
        return 2;
    }
    u32 mask = sized_lo & ~0xFu;
    if (mask == 0) {
        return 0;
    }
    out->kind = PCI_BAR_MEM32;
    out->base = orig_lo & ~0xFu;
    out->size = (u64)(u32)(~mask + 1u);
    return 1;
}


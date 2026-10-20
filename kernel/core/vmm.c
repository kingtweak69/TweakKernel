#include "tweak/vmm.h"
#include "tweak/arch.h"
#include "tweak/layout.h"
#include "tweak/panic.h"
#include "tweak/pmm.h"

extern void arch_text_probe(void);
extern u64 g_bss_probe;

#define MB2 (2ULL << 20)

static u64 g_hhdm_end = TWEAK_HHDM_SIZE;
static u64 g_hhdm_high_bytes;
static u64 g_mmio_next = TWEAK_MMIO_BASE;

void vmm_init(u64 pml4_phys) {
    arch_paging_init(pml4_phys);
    for (u64 off = 0; off < TWEAK_HHDM_SIZE; off += MB2) {
        if (arch_map2m(TWEAK_HHDM_BASE + off, off, TWEAK_VMM_WRITE) != 0) {
            panic("HHDM mapping failed");
        }
    }
    arch_paging_use_hhdm();
    /* The MMIO slot's top-level entry must exist before the first user
     * address space copies the kernel half. */
    if (arch_kernel_slot(TWEAK_MMIO_BASE) != 0) {
        panic("MMIO slot");
    }
}

/* Maps [base, end) of RAM into the HHDM: 2 MiB pages where whole 2 MiB
 * frames are inside, 4 KiB pages at the edges (never rounding a mapping out
 * over a neighbouring hole). */
static int hhdm_map_range(u64 base, u64 end) {
    u64 a = base & ~(TWEAK_PAGE_SIZE - 1);
    while (a < end) {
        u64 phys_ok;
        if ((a & (MB2 - 1)) == 0 && a + MB2 <= end) {
            if (arch_translate(TWEAK_HHDM_BASE + a, &phys_ok, 0) != 0 &&
                arch_map2m(TWEAK_HHDM_BASE + a, a, TWEAK_VMM_WRITE) != 0) {
                return -1;
            }
            a += MB2;
            continue;
        }
        if (arch_translate(TWEAK_HHDM_BASE + a, &phys_ok, 0) != 0 &&
            arch_map4k(TWEAK_HHDM_BASE + a, a, TWEAK_VMM_WRITE) != 0) {
            return -1;
        }
        a += TWEAK_PAGE_SIZE;
    }
    return 0;
}

u64 vmm_map_high(const PhysRegion *regions, u32 count) {
    for (u32 i = 0; i < count; i++) {
        const PhysRegion *r = &regions[i];
        if (r->kind != TWEAK_MEM_USABLE && r->kind != TWEAK_MEM_ACPI_RECLAIM && r->kind != TWEAK_MEM_ACPI_NVS) {
            continue;
        }
        u64 b = r->base;
        u64 e = (r->base + r->length + TWEAK_PAGE_SIZE - 1) & ~(TWEAK_PAGE_SIZE - 1);
        if (e <= TWEAK_HHDM_SIZE) {
            continue;
        }
        if (b < TWEAK_HHDM_SIZE) {
            b = TWEAK_HHDM_SIZE;
        }
        if (e > TWEAK_HHDM_MAX) {
            e = TWEAK_HHDM_MAX;
        }
        if (b >= e) {
            continue;
        }
        if (hhdm_map_range(b, e) != 0) {
            panic("HHDM high mapping failed");
        }
        g_hhdm_high_bytes += e - b;
        if (e > g_hhdm_end) {
            g_hhdm_end = e;
        }
    }
    return g_hhdm_end;
}

u64 vmm_hhdm_end(void) {
    return g_hhdm_end;
}

u64 vmm_hhdm_high_bytes(void) {
    return g_hhdm_high_bytes;
}

/* Register windows: never freed (they live as long as the device does in
 * the kernel). 2 MiB pages when phys and size allow, 4 KiB otherwise. */
u64 vmm_map_mmio(u64 phys, u64 len, u64 cache) {
    if (len == 0 || (cache & ~TWEAK_VMM_CACHE_MASK) || cache == TWEAK_VMM_CACHE_MASK) {
        return 0;
    }
    if (cache == 0) {
        cache = TWEAK_VMM_UC;
    }
    u64 off = phys & (TWEAK_PAGE_SIZE - 1);
    u64 p = phys - off;
    u64 size = (len + off + TWEAK_PAGE_SIZE - 1) & ~(TWEAK_PAGE_SIZE - 1);
    int big = (p & (MB2 - 1)) == 0 && size >= MB2;
    u64 v = g_mmio_next;
    if (big) {
        v = (v + MB2 - 1) & ~(MB2 - 1);
    }
    if (v + size > TWEAK_MMIO_BASE + TWEAK_MMIO_SIZE || p + size < p) {
        return 0;
    }
    u64 done = 0;
    while (done < size) {
        if (big && size - done >= MB2) {
            if (arch_map2m(v + done, p + done, TWEAK_VMM_WRITE | cache) != 0) {
                return 0;
            }
            done += MB2;
        } else {
            if (arch_map4k(v + done, p + done, TWEAK_VMM_WRITE | cache) != 0) {
                return 0;
            }
            done += TWEAK_PAGE_SIZE;
        }
    }
    g_mmio_next = v + size;
    return v + off;
}

u64 vmm_hhdm(u64 phys) {
    return TWEAK_HHDM_BASE + phys;
}

int vmm_self_test(void) {
    u64 phys = pmm_alloc();
    if (phys == 0) {
        return -1;
    }
    u64 virt = TWEAK_HEAP_BASE;
    if (arch_map4k(virt, phys, TWEAK_VMM_WRITE) != 0) {
        return -2;
    }
    volatile u64 *mapped = (volatile u64 *)(uptr)virt;
    *mapped = 0x54574B4D30544553ULL;
    volatile u64 *direct = (volatile u64 *)(uptr)vmm_hhdm(phys);
    if (*direct != 0x54574B4D30544553ULL) {
        return -3;
    }
    u64 got = 0;
    u64 flags = 0;
    if (arch_translate(virt, &got, &flags) != 0 || (got & ~0xFFFULL) != phys) {
        return -4;
    }
    if ((flags & TWEAK_VMM_WRITE) == 0) {
        return -5;
    }
    u64 text_flags = 0;
    if (arch_translate((u64)(uptr)arch_text_probe, 0, &text_flags) != 0) {
        return -6;
    }
    if (text_flags & TWEAK_VMM_WRITE) {
        return -7;
    }
    u64 bss_flags = 0;
    if (arch_translate((u64)(uptr)&g_bss_probe, 0, &bss_flags) != 0) {
        return -8;
    }
    if ((bss_flags & TWEAK_VMM_WRITE) == 0) {
        return -9;
    }
    if (arch_unmap4k(virt) != 0) {
        return -10;
    }
    if (arch_translate(virt, &got, &flags) == 0) {
        return -11;
    }
    pmm_free(phys);
    return 0;
}

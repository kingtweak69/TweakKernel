#include "tweak/vmm.h"
#include "tweak/arch.h"
#include "tweak/console.h"
#include "tweak/layout.h"
#include "tweak/panic.h"
#include "tweak/pmm.h"

extern void arch_text_probe(void);
extern u64 g_bss_probe;

void vmm_init(u64 pml4_phys) {
    arch_paging_init(pml4_phys);
    for (u64 off = 0; off < TWEAK_HHDM_SIZE; off += (2ULL << 20)) {
        if (arch_map2m(TWEAK_HHDM_BASE + off, off, TWEAK_VMM_WRITE) != 0) {
            panic("HHDM mapping failed");
        }
    }
    arch_paging_use_hhdm();
}

void vmm_high_ram(const TweakHandoff *h) {
    const u64 big = 2ULL << 20;
    u64 top = 0;
    for (u32 i = 0; i < h->mem_count; i++) {
        const u64 end = h->mem[i].base + h->mem[i].length;
        if (h->mem[i].kind == TWEAK_MEM_USABLE && end > top) {
            top = end;
        }
    }
    top = (top > TWEAK_HHDM_MAX ? TWEAK_HHDM_MAX : top) & ~(big - 1);
    if (top <= TWEAK_PMM_MAX_PHYS) {
        return;
    }
    const u64 bytes = (top - TWEAK_PMM_MAX_PHYS) / TWEAK_PAGE_SIZE / 8;
    const u64 bitmap = pmm_alloc_contig((bytes + TWEAK_PAGE_SIZE - 1) / TWEAK_PAGE_SIZE);
    if (!bitmap) {
        klog("vmm: no room for the map of RAM above 4 GiB\n");
        return;
    }
    pmm_high_init((void *)(uptr)vmm_hhdm(bitmap), top);
    const u64 before = pmm_free_pages();
    for (u32 i = 0; i < h->mem_count; i++) {
        /* Whole 2 MiB pages of RAM only: the rest of one could be a device. */
        u64 at = (h->mem[i].base + big - 1) & ~(big - 1);
        u64 end = (h->mem[i].base + h->mem[i].length) & ~(big - 1);
        at = at < TWEAK_PMM_MAX_PHYS ? TWEAK_PMM_MAX_PHYS : at;
        end = end > top ? top : end;
        if (h->mem[i].kind != TWEAK_MEM_USABLE) {
            continue;
        }
        for (; at < end; at += big) {
            if (arch_map2m(TWEAK_HHDM_BASE + at, at, TWEAK_VMM_WRITE) != 0) {
                klog("vmm: RAM above %p stays unused\n", (void *)at);
                break;
            }
            pmm_high_add(at, big);
        }
    }
    for (u32 i = 0; i < h->reserve_count; i++) {
        pmm_reserve(h->reserve[i].base, h->reserve[i].length);
    }
    if (h->fb.base && h->fb.size) {
        pmm_reserve(h->fb.base, h->fb.size);
    }
    klog("vmm: %u MiB of RAM above 4 GiB\n", (unsigned)((pmm_free_pages() - before) / 256));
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

#include "tweak/vmm.h"
#include "tweak/arch.h"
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

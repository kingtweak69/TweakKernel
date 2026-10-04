#include "tweak/arch.h"
#include "tweak/layout.h"
#include "tweak/panic.h"
#include "tweak/pmm.h"

static u64 *g_pml4;
static u64 g_pml4_phys;

static u64 *phys_ptr(u64 phys) {
    return (u64 *)(uptr)phys;
}

static void invlpg(u64 virt) {
    __asm__ volatile("invlpg (%0)" ::"r"(virt) : "memory");
}

static u64 alloc_table(void) {
    u64 phys = pmm_alloc();
    if (phys == 0) {
        panic("page-table allocation failed");
    }
    u64 *p = phys_ptr(phys);
    for (int i = 0; i < 512; i++) {
        p[i] = 0;
    }
    return phys;
}

static int next_table(u64 *entry, u64 **out) {
    if (*entry & TWEAK_VMM_PS) {
        return -1;
    }
    if ((*entry & TWEAK_VMM_PRESENT) == 0) {
        u64 phys = alloc_table();
        *entry = (phys & 0x000FFFFFFFFFF000ULL) | TWEAK_VMM_PRESENT | TWEAK_VMM_WRITE;
    }
    *out = phys_ptr(*entry & 0x000FFFFFFFFFF000ULL);
    return 0;
}

void arch_paging_init(u64 pml4_phys) {
    g_pml4_phys = pml4_phys & ~0xFFFULL;
    g_pml4 = phys_ptr(g_pml4_phys);
}

int arch_map2m(u64 virt, u64 phys, u64 flags) {
    if (((virt | phys) & ((1ULL << 21) - 1)) != 0 || g_pml4 == 0) {
        return -1;
    }
    u64 i4 = (virt >> 39) & 0x1FF;
    u64 i3 = (virt >> 30) & 0x1FF;
    u64 i2 = (virt >> 21) & 0x1FF;
    u64 *pdpt = 0;
    u64 *pd = 0;
    if (next_table(&g_pml4[i4], &pdpt) != 0) {
        return -1;
    }
    if (next_table(&pdpt[i3], &pd) != 0) {
        return -1;
    }
    if ((pd[i2] & TWEAK_VMM_PRESENT) && (pd[i2] & TWEAK_VMM_PS) == 0) {
        return -1;
    }
    pd[i2] = (phys & ~((1ULL << 21) - 1)) | (flags & ~TWEAK_VMM_PS) | TWEAK_VMM_PRESENT | TWEAK_VMM_PS;
    invlpg(virt);
    return 0;
}

int arch_map4k(u64 virt, u64 phys, u64 flags) {
    if (((virt | phys) & 0xFFF) != 0 || g_pml4 == 0) {
        return -1;
    }
    u64 i4 = (virt >> 39) & 0x1FF;
    u64 i3 = (virt >> 30) & 0x1FF;
    u64 i2 = (virt >> 21) & 0x1FF;
    u64 i1 = (virt >> 12) & 0x1FF;
    u64 *pdpt = 0;
    u64 *pd = 0;
    u64 *pt = 0;
    if (next_table(&g_pml4[i4], &pdpt) != 0 || next_table(&pdpt[i3], &pd) != 0) {
        return -1;
    }
    if (pd[i2] & TWEAK_VMM_PS) {
        return -1;
    }
    if (next_table(&pd[i2], &pt) != 0) {
        return -1;
    }
    pt[i1] = (phys & 0x000FFFFFFFFFF000ULL) | (flags & ~TWEAK_VMM_PS) | TWEAK_VMM_PRESENT;
    invlpg(virt);
    return 0;
}

int arch_unmap4k(u64 virt) {
    if ((virt & 0xFFF) != 0 || g_pml4 == 0) {
        return -1;
    }
    u64 i4 = (virt >> 39) & 0x1FF;
    u64 i3 = (virt >> 30) & 0x1FF;
    u64 i2 = (virt >> 21) & 0x1FF;
    u64 i1 = (virt >> 12) & 0x1FF;
    if ((g_pml4[i4] & TWEAK_VMM_PRESENT) == 0) {
        return -1;
    }
    u64 *pdpt = phys_ptr(g_pml4[i4] & 0x000FFFFFFFFFF000ULL);
    if ((pdpt[i3] & TWEAK_VMM_PRESENT) == 0 || (pdpt[i3] & TWEAK_VMM_PS)) {
        return -1;
    }
    u64 *pd = phys_ptr(pdpt[i3] & 0x000FFFFFFFFFF000ULL);
    if ((pd[i2] & TWEAK_VMM_PRESENT) == 0 || (pd[i2] & TWEAK_VMM_PS)) {
        return -1;
    }
    u64 *pt = phys_ptr(pd[i2] & 0x000FFFFFFFFFF000ULL);
    pt[i1] = 0;
    invlpg(virt);
    return 0;
}

int arch_translate(u64 virt, u64 *phys_out, u64 *flags_out) {
    if (g_pml4 == 0) {
        return -1;
    }
    u64 i4 = (virt >> 39) & 0x1FF;
    u64 i3 = (virt >> 30) & 0x1FF;
    u64 i2 = (virt >> 21) & 0x1FF;
    u64 i1 = (virt >> 12) & 0x1FF;
    u64 e4 = g_pml4[i4];
    if ((e4 & TWEAK_VMM_PRESENT) == 0) {
        return -1;
    }
    u64 *pdpt = phys_ptr(e4 & 0x000FFFFFFFFFF000ULL);
    u64 e3 = pdpt[i3];
    if ((e3 & TWEAK_VMM_PRESENT) == 0) {
        return -1;
    }
    u64 *pd = phys_ptr(e3 & 0x000FFFFFFFFFF000ULL);
    u64 e2 = pd[i2];
    if ((e2 & TWEAK_VMM_PRESENT) == 0) {
        return -1;
    }
    if (e2 & TWEAK_VMM_PS) {
        if (phys_out) {
            *phys_out = (e2 & 0x000FFFFFFFE00000ULL) | (virt & ((1ULL << 21) - 1));
        }
        if (flags_out) {
            *flags_out = e2;
        }
        return 0;
    }
    u64 *pt = phys_ptr(e2 & 0x000FFFFFFFFFF000ULL);
    u64 e1 = pt[i1];
    if ((e1 & TWEAK_VMM_PRESENT) == 0) {
        return -1;
    }
    if (phys_out) {
        *phys_out = (e1 & 0x000FFFFFFFFFF000ULL) | (virt & 0xFFF);
    }
    if (flags_out) {
        *flags_out = e1;
    }
    return 0;
}

__attribute__((noinline, used)) void arch_text_probe(void) {
    __asm__ volatile("" ::: "memory");
}

u64 g_bss_probe;

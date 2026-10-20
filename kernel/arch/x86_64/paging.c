#include "tweak/arch.h"
#include "tweak/layout.h"
#include "tweak/panic.h"
#include "tweak/pmm.h"
#include "tweak/userva.h"

static u64 *g_pml4;
static u64 g_pml4_phys;
static int g_use_hhdm;
static u32 *g_user_charge;

static void charge_page(void) {
    if (g_user_charge) {
        (*g_user_charge)++;
    }
}

void arch_user_charge(u32 *counter) {
    g_user_charge = counter;
}

u64 arch_kernel_cr3(void) {
    return g_pml4_phys;
}
static int g_nxe;
/* 1 << MAXPHYADDR once cpu.c has read CPUID; 52 bits until then. */
static u64 g_phys_limit = 1ULL << 52;

void arch_paging_set_phys_limit(u64 limit) {
    g_phys_limit = limit;
}

u64 arch_phys_limit(void) {
    return g_phys_limit;
}

#define PTE_PWT (1ULL << 3)
#define PTE_PCD (1ULL << 4)
#define PTE_PAT_4K (1ULL << 7)
#define PTE_PAT_2M (1ULL << 12)

/* Abstract cache mode -> PAT index bits (layout.h has the PAT programming).
 * WC is index 4 (PAT), UC index 3 (PCD|PWT), WB index 0. */
static u64 hw_cache(u64 flags, int large) {
    if (flags & TWEAK_VMM_WC) {
        return large ? PTE_PAT_2M : PTE_PAT_4K;
    }
    if (flags & TWEAK_VMM_UC) {
        return PTE_PCD | PTE_PWT;
    }
    return 0;
}

static u64 *phys_ptr(u64 phys) {
    return arch_page_pointer(phys, g_use_hhdm);
}

static void invlpg(u64 virt) {
    arch_invalidate_page(virt);
}

static u64 alloc_table(void) {
    u64 phys = pmm_alloc();
    if (phys == 0) {
        return 0;
    }
    u64 *p = phys_ptr(phys);
    for (int i = 0; i < 512; i++) {
        p[i] = 0;
    }
    charge_page();
    return phys;
}

static int next_table(u64 *entry, u64 **out) {
    if (*entry & TWEAK_VMM_PS) {
        return -1;
    }
    if ((*entry & TWEAK_VMM_PRESENT) == 0) {
        u64 phys = alloc_table();
        if (!phys) return -1;
        *entry = (phys & 0x000FFFFFFFFFF000ULL) | TWEAK_VMM_PRESENT | TWEAK_VMM_WRITE;
    }
    *out = phys_ptr(*entry & 0x000FFFFFFFFFF000ULL);
    return 0;
}

void arch_paging_init(u64 pml4_phys) {
    g_pml4_phys = pml4_phys & ~0xFFFULL;
    g_pml4 = phys_ptr(g_pml4_phys);
}

int arch_kernel_slot(u64 virt) {
    u64 *pdpt = 0;
    if (g_pml4 == 0 || virt < 0xFFFF800000000000ULL) {
        return -1;
    }
    return next_table(&g_pml4[(virt >> 39) & 0x1FF], &pdpt);
}

void arch_paging_use_hhdm(void) {
    g_use_hhdm = 1;
    g_pml4 = phys_ptr(g_pml4_phys);
}

static u64 leaf_flags(u64 flags) {
    if (g_nxe && (flags & TWEAK_VMM_WRITE)) {
        flags |= TWEAK_VMM_NX;
    }
    return flags;
}

static void nx_writable(u64 *entry) {
    if ((*entry & TWEAK_VMM_PRESENT) == 0) {
        return;
    }
    if (*entry & TWEAK_VMM_WRITE) {
        *entry |= TWEAK_VMM_NX;
    }
}

void arch_paging_apply_nx(void) {
    if (!g_use_hhdm || g_pml4 == 0) {
        panic("NX retrofit before the higher-half map");
    }
    g_nxe = 1;
    for (int i4 = 256; i4 < 512; i4++) {
        u64 e4 = g_pml4[i4];
        if ((e4 & TWEAK_VMM_PRESENT) == 0 || (e4 & TWEAK_VMM_PS)) {
            continue;
        }
        u64 *pdpt = phys_ptr(e4 & 0x000FFFFFFFFFF000ULL);
        for (int i3 = 0; i3 < 512; i3++) {
            u64 e3 = pdpt[i3];
            if ((e3 & TWEAK_VMM_PRESENT) == 0) {
                continue;
            }
            if (e3 & TWEAK_VMM_PS) {
                nx_writable(&pdpt[i3]);
                continue;
            }
            u64 *pd = phys_ptr(e3 & 0x000FFFFFFFFFF000ULL);
            for (int i2 = 0; i2 < 512; i2++) {
                u64 e2 = pd[i2];
                if ((e2 & TWEAK_VMM_PRESENT) == 0) {
                    continue;
                }
                if (e2 & TWEAK_VMM_PS) {
                    nx_writable(&pd[i2]);
                    continue;
                }
                u64 *pt = phys_ptr(e2 & 0x000FFFFFFFFFF000ULL);
                for (int i1 = 0; i1 < 512; i1++) {
                    nx_writable(&pt[i1]);
                }
            }
        }
    }
    arch_load_cr3(arch_read_cr3());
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
    pd[i2] = (phys & ~((1ULL << 21) - 1)) | (leaf_flags(flags) & ~(TWEAK_VMM_PS | TWEAK_VMM_CACHE_MASK)) |
             hw_cache(flags, 1) | TWEAK_VMM_PRESENT | TWEAK_VMM_PS;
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
    pt[i1] = (phys & 0x000FFFFFFFFFF000ULL) | (leaf_flags(flags) & ~(TWEAK_VMM_PS | TWEAK_VMM_CACHE_MASK)) |
             hw_cache(flags, 0) | TWEAK_VMM_PRESENT;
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

static int translate_root(u64 pml4_phys, u64 virt, u64 *phys_out, u64 *flags_out) {
    u64 *root = phys_ptr(pml4_phys & ~0xFFFULL);
    u64 i4 = (virt >> 39) & 0x1FF;
    u64 i3 = (virt >> 30) & 0x1FF;
    u64 i2 = (virt >> 21) & 0x1FF;
    u64 i1 = (virt >> 12) & 0x1FF;
    u64 e4 = root[i4];
    if ((e4 & TWEAK_VMM_PRESENT) == 0) {
        return -1;
    }
    u64 *pdpt = phys_ptr(e4 & 0x000FFFFFFFFFF000ULL);
    u64 e3 = pdpt[i3];
    if ((e3 & TWEAK_VMM_PRESENT) == 0 || (e3 & TWEAK_VMM_PS)) {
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

int arch_translate(u64 virt, u64 *phys_out, u64 *flags_out) {
    if (g_pml4 == 0) {
        return -1;
    }
    return translate_root(g_pml4_phys, virt, phys_out, flags_out);
}

__attribute__((noinline, used)) void arch_text_probe(void) {
    __asm__ volatile("" ::: "memory");
}

u64 g_bss_probe;

/* User-half intermediate tables are always created user/writable: the leaf
 * alone decides access. M4 needs that for inaccessible (NX-only) leaves that
 * share a table with later user leaves. A pre-existing supervisor parent in
 * the user half is still never upgraded. */
static int user_next(u64 *entry, u64 **out, u64 flags) {
    (void)flags;
    if (*entry & TWEAK_VMM_PS) {
        return -1;
    }
    if ((*entry & TWEAK_VMM_PRESENT) == 0) {
        u64 phys = alloc_table();
        if (!phys) return -1;
        *entry = (phys & 0x000FFFFFFFFFF000ULL) | TWEAK_VMM_PRESENT | TWEAK_VMM_WRITE | TWEAK_VMM_USER;
    } else if ((*entry & TWEAK_VMM_USER) == 0) {
        return -1;
    }
    *out = phys_ptr(*entry & 0x000FFFFFFFFFF000ULL);
    return 0;
}

/* Accepted user-half leaf permissions: USER with optional WRITE (then NX
 * is required), or exactly NX for a committed but inaccessible page. M7: an
 * accessible leaf may also carry one cache mode (WC or UC) for device maps. */
static int user_leaf_flags_ok(u64 flags) {
    u64 cache = flags & TWEAK_VMM_CACHE_MASK;
    if (cache == TWEAK_VMM_CACHE_MASK) {
        return 0;
    }
    if (cache) {
        flags &= ~TWEAK_VMM_CACHE_MASK;
        if (flags == TWEAK_VMM_NX) {
            return 0;
        }
    }
    if (flags == TWEAK_VMM_NX) {
        return 1;
    }
    if (flags & ~(TWEAK_VMM_USER | TWEAK_VMM_WRITE | TWEAK_VMM_NX)) {
        return 0;
    }
    if ((flags & TWEAK_VMM_USER) == 0) {
        return 0;
    }
    return !((flags & TWEAK_VMM_WRITE) && (flags & TWEAK_VMM_NX) == 0);
}

u64 arch_user_pml4_new(void) {
    if (!g_use_hhdm || g_pml4 == 0) {
        panic("user page tables require the higher-half map");
    }
    u64 phys = alloc_table();
    if (!phys) return 0;
    u64 *dst = phys_ptr(phys);
    for (int i = 256; i < 512; i++) {
        dst[i] = g_pml4[i] & ~TWEAK_VMM_USER;
    }
    return phys;
}

int arch_user_map4k(u64 pml4_phys, u64 virt, u64 phys, u64 flags) {
    if (((virt | phys | pml4_phys) & 0xFFF) != 0 || !g_use_hhdm || !pml4_phys || !phys) {
        return -1;
    }
    if (virt == 0 || virt >= TWEAK_USER_LIMIT || phys >= g_phys_limit || !user_leaf_flags_ok(flags)) {
        return -1;
    }
    u64 *root = phys_ptr(pml4_phys & ~0xFFFULL);
    u64 i4 = (virt >> 39) & 0x1FF;
    u64 i3 = (virt >> 30) & 0x1FF;
    u64 i2 = (virt >> 21) & 0x1FF;
    u64 i1 = (virt >> 12) & 0x1FF;
    u64 *pdpt = 0;
    u64 *pd = 0;
    u64 *pt = 0;
    if (user_next(&root[i4], &pdpt, flags) != 0 || user_next(&pdpt[i3], &pd, flags) != 0) {
        return -1;
    }
    if (pd[i2] & TWEAK_VMM_PS) {
        return -1;
    }
    if (user_next(&pd[i2], &pt, flags) != 0) {
        return -1;
    }
    if (pt[i1] & TWEAK_VMM_PRESENT) return -1;
    pt[i1] = (phys & 0x000FFFFFFFFFF000ULL) | (flags & ~(TWEAK_VMM_PS | TWEAK_VMM_CACHE_MASK)) | hw_cache(flags, 0) |
             TWEAK_VMM_PRESENT;
    invlpg(virt);
    return 0;
}

int arch_user_unmap4k(u64 pml4_phys, u64 virt, u64 *phys_out) {
    if (!g_use_hhdm || !pml4_phys || ((virt | pml4_phys) & 0xFFF) != 0 || virt >= TWEAK_USER_LIMIT) {
        return -1;
    }
    u64 *root = phys_ptr(pml4_phys & ~0xFFFULL);
    u64 i4 = (virt >> 39) & 0x1FF;
    u64 i3 = (virt >> 30) & 0x1FF;
    u64 i2 = (virt >> 21) & 0x1FF;
    u64 i1 = (virt >> 12) & 0x1FF;
    u64 e4 = root[i4];
    if ((e4 & TWEAK_VMM_PRESENT) == 0 || (e4 & TWEAK_VMM_PS)) {
        return -1;
    }
    u64 *pdpt = phys_ptr(e4 & 0x000FFFFFFFFFF000ULL);
    u64 e3 = pdpt[i3];
    if ((e3 & TWEAK_VMM_PRESENT) == 0 || (e3 & TWEAK_VMM_PS)) {
        return -1;
    }
    u64 *pd = phys_ptr(e3 & 0x000FFFFFFFFFF000ULL);
    u64 e2 = pd[i2];
    if ((e2 & TWEAK_VMM_PRESENT) == 0 || (e2 & TWEAK_VMM_PS)) {
        return -1;
    }
    u64 *pt = phys_ptr(e2 & 0x000FFFFFFFFFF000ULL);
    u64 e1 = pt[i1];
    /* Bit 7 of a 4 KiB leaf is PAT (WC device maps), not PS. */
    if ((e1 & TWEAK_VMM_PRESENT) == 0) {
        return -1;
    }
    u64 phys = e1 & 0x000FFFFFFFFFF000ULL;
    pt[i1] = 0;
    invlpg(virt);
    if (phys_out) {
        *phys_out = phys;
    }
    return 0;
}

static void capture_levels(u64 pml4_phys, u64 virt, u64 *e4, u64 *e3, u64 *e2, u64 *e1) {
    *e4 = 0;
    *e3 = 0;
    *e2 = 0;
    *e1 = 0;
    if (!g_use_hhdm || !pml4_phys || (pml4_phys & 0xFFF)) {
        return;
    }
    u64 *root = phys_ptr(pml4_phys & ~0xFFFULL);
    u64 i4 = (virt >> 39) & 0x1FF;
    u64 i3 = (virt >> 30) & 0x1FF;
    u64 i2 = (virt >> 21) & 0x1FF;
    u64 i1 = (virt >> 12) & 0x1FF;
    *e4 = root[i4];
    if ((*e4 & TWEAK_VMM_PRESENT) == 0 || (*e4 & TWEAK_VMM_PS)) {
        return;
    }
    u64 *pdpt = phys_ptr(*e4 & 0x000FFFFFFFFFF000ULL);
    *e3 = pdpt[i3];
    if ((*e3 & TWEAK_VMM_PRESENT) == 0 || (*e3 & TWEAK_VMM_PS)) {
        return;
    }
    u64 *pd = phys_ptr(*e3 & 0x000FFFFFFFFFF000ULL);
    *e2 = pd[i2];
    if ((*e2 & TWEAK_VMM_PRESENT) == 0 || (*e2 & TWEAK_VMM_PS)) {
        return;
    }
    u64 *pt = phys_ptr(*e2 & 0x000FFFFFFFFFF000ULL);
    *e1 = pt[i1];
}

int arch_user_accessible(u64 pml4_phys, u64 virt, u64 len, int write) {
    if (user_span_ok(virt, len) != 0 || !g_use_hhdm) {
        return -1;
    }
    u64 addr = virt;
    u64 end = virt + len;
    while (addr < end) {
        u64 e4 = 0;
        u64 e3 = 0;
        u64 e2 = 0;
        u64 e1 = 0;
        capture_levels(pml4_phys, addr, &e4, &e3, &e2, &e1);
        if (user_pte_chain_ok(e4, e3, e2, e1, write) != 0) {
            return -1;
        }
        u64 next = (addr + TWEAK_PAGE_SIZE) & ~0xFFFULL;
        if (next <= addr) {
            return -1;
        }
        addr = next;
    }
    return 0;
}

static u32 free_owned(u64 entry) {
    u64 phys = entry & 0x000FFFFFFFFFF000ULL;
    if (phys == 0) {
        return 0;
    }
    pmm_free(phys);
    return 1;
}

u32 arch_user_as_destroy(u64 pml4_phys) {
    if (!g_use_hhdm || pml4_phys == 0) {
        return 0;
    }
    u64 root_phys = pml4_phys & ~0xFFFULL;
    u64 *root = phys_ptr(root_phys);
    u32 freed = 0;
    for (int i4 = 0; i4 < 256; i4++) {
        u64 e4 = root[i4];
        if ((e4 & TWEAK_VMM_PRESENT) == 0 || (e4 & TWEAK_VMM_PS)) {
            continue;
        }
        u64 *pdpt = phys_ptr(e4 & 0x000FFFFFFFFFF000ULL);
        for (int i3 = 0; i3 < 512; i3++) {
            u64 e3 = pdpt[i3];
            if ((e3 & TWEAK_VMM_PRESENT) == 0 || (e3 & TWEAK_VMM_PS)) {
                continue;
            }
            u64 *pd = phys_ptr(e3 & 0x000FFFFFFFFFF000ULL);
            for (int i2 = 0; i2 < 512; i2++) {
                u64 e2 = pd[i2];
                if ((e2 & TWEAK_VMM_PRESENT) == 0 || (e2 & TWEAK_VMM_PS)) {
                    continue;
                }
                u64 *pt = phys_ptr(e2 & 0x000FFFFFFFFFF000ULL);
                for (int i1 = 0; i1 < 512; i1++) {
                    u64 e1 = pt[i1];
                    /* Leaves with a cache mode (PAT, PCD or PWT) map device
                     * memory and own no frame; vm_teardown normally removed
                     * them already. */
                    if ((e1 & TWEAK_VMM_PRESENT) == 0 || (e1 & (PTE_PAT_4K | PTE_PCD | PTE_PWT))) {
                        pt[i1] = 0;
                        continue;
                    }
                    freed += free_owned(e1);
                    pt[i1] = 0;
                }
                freed += free_owned(e2);
                pd[i2] = 0;
            }
            freed += free_owned(e3);
            pdpt[i3] = 0;
        }
        freed += free_owned(e4);
        root[i4] = 0;
    }
    pmm_free(root_phys);
    freed++;
    return freed;
}

/* Validate every page before mutation: failure never partially protects a map.
 * Called only with IRQs disabled on UP; future SMP needs an AS lock + shootdown.
 */
int arch_user_protect(u64 root_phys, u64 base, u64 len, u64 flags) {
    if (!root_phys || ((root_phys | base | len) & 0xFFF) ||
        (flags & ~(TWEAK_VMM_USER | TWEAK_VMM_WRITE | TWEAK_VMM_NX)) ||
        !(flags & TWEAK_VMM_USER) ||
        ((flags & TWEAK_VMM_WRITE) && !(flags & TWEAK_VMM_NX)) ||
        arch_user_accessible(root_phys, base, len, 0)) return -1;
    for (u64 va = base; va < base + len; va += TWEAK_PAGE_SIZE) {
        u64 *p = phys_ptr(root_phys);
        p = phys_ptr(p[(va >> 39) & 511] & 0x000FFFFFFFFFF000ULL);
        p = phys_ptr(p[(va >> 30) & 511] & 0x000FFFFFFFFFF000ULL);
        p = phys_ptr(p[(va >> 21) & 511] & 0x000FFFFFFFFFF000ULL);
        u64 *leaf = &p[(va >> 12) & 511];
        *leaf = (*leaf & ~(TWEAK_VMM_WRITE | TWEAK_VMM_NX)) | flags;
        invlpg(va);
    }
    return 0;
}

/* Walks one user-half address. Returns 0 and the leaf for a present 4 KiB
 * leaf whose parents are user tables. Otherwise returns -1 and, when the
 * walk stopped above the leaf level, the number of bytes from virt to the
 * end of that absent table range so sparse scans can skip it. */
int arch_user_probe(u64 root_phys, u64 virt, u64 *leaf_out, u64 *skip_out) {
    if (skip_out) {
        *skip_out = TWEAK_PAGE_SIZE - (virt & 0xFFF);
    }
    if (!g_use_hhdm || !root_phys || (root_phys & 0xFFF) || virt >= TWEAK_USER_LIMIT) {
        return -1;
    }
    static const u64 span[4] = {1ULL << 39, 1ULL << 30, 1ULL << 21, 1ULL << 12};
    u64 *table = phys_ptr(root_phys);
    for (int level = 0; level < 4; level++) {
        u64 e = table[(virt >> (39 - 9 * level)) & 0x1FF];
        if (level == 3) {
            if ((e & TWEAK_VMM_PRESENT) == 0) {
                return -1;
            }
            if (leaf_out) {
                *leaf_out = e;
            }
            return 0;
        }
        if ((e & TWEAK_VMM_PRESENT) == 0 || (e & TWEAK_VMM_PS) || (e & TWEAK_VMM_USER) == 0) {
            if (skip_out && (e & TWEAK_VMM_PRESENT) == 0) {
                *skip_out = span[level] - (virt & (span[level] - 1));
            }
            return -1;
        }
        table = phys_ptr(e & 0x000FFFFFFFFFF000ULL);
    }
    return -1;
}

/* Replaces the permission bits of one present user-half leaf. The caller
 * validates the whole range first; this never creates or frees anything. */
int arch_user_leaf_set(u64 root_phys, u64 virt, u64 flags) {
    if ((virt & 0xFFF) || !user_leaf_flags_ok(flags) || arch_user_probe(root_phys, virt, 0, 0) != 0) {
        return -1;
    }
    u64 *p = phys_ptr(root_phys);
    p = phys_ptr(p[(virt >> 39) & 511] & 0x000FFFFFFFFFF000ULL);
    p = phys_ptr(p[(virt >> 30) & 511] & 0x000FFFFFFFFFF000ULL);
    p = phys_ptr(p[(virt >> 21) & 511] & 0x000FFFFFFFFFF000ULL);
    u64 *leaf = &p[(virt >> 12) & 511];
    *leaf = (*leaf & ~(TWEAK_VMM_USER | TWEAK_VMM_WRITE | TWEAK_VMM_NX)) | flags;
    invlpg(virt);
    return 0;
}

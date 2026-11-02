#include "tweak/iommu.h"
#include "tweak/layout.h"
#include "tweak/pmm.h"
#include "tweak/vmm.h"

/* AMD-Vi v1 page table entries: PR (bit 0), NextLevel (11:9; 0 for a 4 KiB
 * leaf, otherwise the level of the table it points to), address (51:12),
 * FC force-coherent (60), IR (61), IW (62). Permissions are ANDed down the
 * walk, so directory entries carry both. */
#define IO_PR (1ULL << 0)
#define IO_NL_SHIFT 9
#define IO_ADDR 0x000FFFFFFFFFF000ULL
#define IO_FC (1ULL << 60)
#define IO_IR (1ULL << 61)
#define IO_IW (1ULL << 62)

static u64 *table(u64 phys) {
    return (u64 *)(uptr)vmm_hhdm(phys);
}

static u64 new_table(IoPt *pt) {
    u64 p = pmm_alloc();
    if (!p) {
        return 0;
    }
    u64 *t = table(p);
    for (u32 i = 0; i < 512; i++) {
        t[i] = 0;
    }
    pt->pages++;
    return p;
}

int iopt_init(IoPt *pt) {
    pt->pages = 0;
    pt->root = new_table(pt);
    return pt->root ? 0 : -2;
}

static u32 index_at(u64 iova, u32 level) {
    return (u32)((iova >> (12 + 9 * (level - 1))) & 0x1FF);
}

/* The level-1 entry for iova, creating tables when `create`. */
static u64 *leaf_slot(IoPt *pt, u64 iova, int create, int *oom) {
    u64 cur = pt->root;
    for (u32 level = IOPT_LEVELS; level > 1; level--) {
        u64 *e = &table(cur)[index_at(iova, level)];
        if ((*e & IO_PR) == 0) {
            if (!create) {
                return 0;
            }
            u64 next = new_table(pt);
            if (!next) {
                *oom = 1;
                return 0;
            }
            *e = next | IO_PR | ((u64)(level - 1) << IO_NL_SHIFT) | IO_IR | IO_IW;
        }
        cur = *e & IO_ADDR;
    }
    return &table(cur)[index_at(iova, 1)];
}

int iopt_map(IoPt *pt, u64 iova, u64 phys, int write) {
    if (!pt->root || ((iova | phys) & 0xFFF) || iova >= IOPT_IOVA_LIMIT || (phys & ~IO_ADDR)) {
        return -1;
    }
    int oom = 0;
    u64 *slot = leaf_slot(pt, iova, 1, &oom);
    if (!slot) {
        return oom ? -2 : -1;
    }
    if (*slot & IO_PR) {
        return -1;
    }
    *slot = phys | IO_PR | IO_FC | IO_IR | (write ? IO_IW : 0);
    return 0;
}

int iopt_unmap(IoPt *pt, u64 iova, u64 *phys_out) {
    if (!pt->root || (iova & 0xFFF) || iova >= IOPT_IOVA_LIMIT) {
        return -1;
    }
    int oom = 0;
    u64 *slot = leaf_slot(pt, iova, 0, &oom);
    if (!slot || (*slot & IO_PR) == 0) {
        return -1;
    }
    if (phys_out) {
        *phys_out = *slot & IO_ADDR;
    }
    *slot = 0;
    return 0;
}

int iopt_lookup(const IoPt *pt, u64 iova, u64 *phys_out, int *write_out) {
    if (!pt->root || iova >= IOPT_IOVA_LIMIT) {
        return -1;
    }
    int oom = 0;
    u64 *slot = leaf_slot((IoPt *)pt, iova & ~0xFFFULL, 0, &oom);
    if (!slot || (*slot & IO_PR) == 0) {
        return -1;
    }
    if (phys_out) {
        *phys_out = (*slot & IO_ADDR) | (iova & 0xFFF);
    }
    if (write_out) {
        *write_out = (*slot & IO_IW) != 0;
    }
    return 0;
}

static u32 free_level(u64 phys, u32 level) {
    u32 n = 0;
    if (level > 1) {
        u64 *t = table(phys);
        for (u32 i = 0; i < 512; i++) {
            if (t[i] & IO_PR) {
                n += free_level(t[i] & IO_ADDR, level - 1);
            }
        }
    }
    pmm_free(phys);
    return n + 1;
}

u32 iopt_destroy(IoPt *pt) {
    if (!pt->root) {
        return 0;
    }
    u32 n = free_level(pt->root, IOPT_LEVELS);
    pt->root = 0;
    pt->pages = 0;
    return n;
}

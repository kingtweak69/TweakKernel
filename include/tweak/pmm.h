#pragma once

#include "tweak/bootinfo.h"

void pmm_init(const PhysRegion *regions, u32 count);
void pmm_reserve(u64 base, u64 length);
u64 pmm_alloc(void);
void pmm_free(u64 phys);
u64 pmm_free_pages(void);
u64 pmm_usable_pages(void);
int pmm_self_test(void);
/* M7: RAM above 4 GiB. Call after vmm_init mapped it in the HHDM up to
 * mapped_end, then re-apply reservations. Returns -1 if no high region can
 * hold the bitmap. pmm_alloc prefers high pages; pmm_alloc_low never gives
 * one. pmm_high_self_test returns 1 when there is no high RAM. */
int pmm_init_high(const PhysRegion *regions, u32 count, u64 mapped_end);
u64 pmm_alloc_low(void);
/* M7: contiguous pages (align in pages, a power of two); 0 when none. */
u64 pmm_alloc_contig(u64 pages, u64 align);
u64 pmm_high_free_pages(void);
u64 pmm_high_usable_pages(void);
int pmm_high_self_test(void);

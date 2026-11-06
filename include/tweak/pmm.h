#pragma once

#include "tweak/bootinfo.h"

void pmm_init(const PhysRegion *regions, u32 count);
void pmm_reserve(u64 base, u64 length);
u64 pmm_alloc(void);
u64 pmm_alloc_contig(u64 npages);
void pmm_free(u64 phys);
u64 pmm_free_pages(void);
u64 pmm_usable_pages(void);
int pmm_self_test(void);

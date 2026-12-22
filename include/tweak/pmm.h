#pragma once

#include "tweak/bootinfo.h"

void pmm_init(const PhysRegion *regions, u32 count);
void pmm_reserve(u64 base, u64 length);
u64 pmm_alloc(void); /* below 4 GiB */
/* A page for a program or the file cache: above 4 GiB while there is one. */
u64 pmm_alloc_any(void);
u64 pmm_alloc_contig(u64 npages);
void pmm_free(u64 phys);
u64 pmm_free_pages(void);
u64 pmm_usable_pages(void);
/* RAM from 4 GiB up to `top`: `bitmap` has one bit per page, all of it to be
 * filled in here; then each run of RAM (already in the direct map). */
void pmm_high_init(void *bitmap, u64 top);
void pmm_high_add(u64 base, u64 length);
int pmm_self_test(void);

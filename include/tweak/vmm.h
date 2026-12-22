#pragma once

#include "tweak/bootinfo.h"

void vmm_init(u64 pml4_phys);
/* Puts RAM above 4 GiB into the direct map and the page allocator. */
void vmm_high_ram(const TweakHandoff *h);
int vmm_self_test(void);
u64 vmm_hhdm(u64 phys);

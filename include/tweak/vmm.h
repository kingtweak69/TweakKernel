#pragma once

#include "tweak/types.h"

void vmm_init(u64 pml4_phys);
int vmm_self_test(void);
u64 vmm_hhdm(u64 phys);

#pragma once

#include "tweak/bootinfo.h"

void vmm_init(u64 pml4_phys);
int vmm_self_test(void);
u64 vmm_hhdm(u64 phys);
/* M7: map RAM and ACPI regions above 4 GiB into the HHDM; returns the end
 * of the HHDM (physical). */
u64 vmm_map_high(const PhysRegion *regions, u32 count);
u64 vmm_hhdm_end(void);
u64 vmm_hhdm_high_bytes(void);
/* M7: maps a register window (cache: TWEAK_VMM_UC (default when 0) or
 * TWEAK_VMM_WC) into the kernel MMIO slot. Returns the virtual address of
 * phys (same page offset), or 0. */
u64 vmm_map_mmio(u64 phys, u64 len, u64 cache);

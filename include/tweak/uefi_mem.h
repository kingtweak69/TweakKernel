#pragma once

#include "tweak/bootinfo.h"

/* Normalize a UEFI memory map. desc_size is the firmware stride, which may be
 * larger than the 40-byte base descriptor. Returns the number of regions
 * written, capped by `cap`. Truncation is reported by a smaller count.
 */
u32 tweak_uefi_kind(u32 efi_type);
u32 tweak_normalize_uefi_map(const void *raw, u64 desc_size, u64 count, PhysRegion *out, u32 cap);
const char *tweak_mem_kind_name(u32 kind);

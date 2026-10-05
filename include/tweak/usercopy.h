#pragma once
#include "tweak/types.h"
/* UP, IRQs disabled, current address space only. Full-span validation before
 * copying: errors write no bytes. Mapping mutation cannot interleave. */
int copy_from_user(u64 root, void *dst, u64 src, u64 len);
int copy_to_user(u64 root, u64 dst, const void *src, u64 len);

#pragma once

#include "tweak/types.h"

/* x86_64 virtual layout chosen for TweakKernel, not borrowed from Linux.
 * Higher-half kernel image sits in the top 2 GiB so the small kernel code
 * model can address it. HHDM and the kernel heap use distinct PML4 slots.
 */
#define TWEAK_PAGE_SIZE 4096ULL
#define TWEAK_KERNEL_VMA 0xFFFFFFFF80000000ULL
#define TWEAK_KERNEL_LMA 0x0000000000200000ULL
#define TWEAK_HHDM_BASE 0xFFFF800000000000ULL
#define TWEAK_HHDM_SIZE (4ULL << 30)
#define TWEAK_HEAP_BASE 0xFFFF808000000000ULL
#define TWEAK_HEAP_SIZE (64ULL << 20)
#define TWEAK_IDENT_LIMIT (4ULL << 30)
#define TWEAK_PMM_MAX_PHYS (4ULL << 30)

#define TWEAK_VMM_PRESENT (1ULL << 0)
#define TWEAK_VMM_WRITE (1ULL << 1)
#define TWEAK_VMM_USER (1ULL << 2)
#define TWEAK_VMM_PS (1ULL << 7)
#define TWEAK_VMM_NX (1ULL << 63)

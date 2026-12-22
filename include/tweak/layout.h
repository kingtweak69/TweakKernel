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
#define TWEAK_HHDM_SIZE (4ULL << 30) /* always mapped, RAM or not */
/* RAM above 4 GiB: direct-mapped after it, only where there is RAM. */
#define TWEAK_HHDM_MAX (256ULL << 30)
#define TWEAK_HEAP_BASE 0xFFFF808000000000ULL
#define TWEAK_HEAP_SIZE (64ULL << 20)
/* M7: uncached device-register window (PML4[258]). Populated at boot, before
 * the first user address space copies the kernel half. */
#define TWEAK_MMIO_BASE 0xFFFF810000000000ULL
#define TWEAK_MMIO_SIZE (1ULL << 30)
/* Framebuffer window (PML4[259]): the firmware's framebuffer, wherever it
 * is in physical memory (laptops put it far above 4 GiB, past the HHDM).
 * Mapped at boot, before the first user address space copies the kernel
 * half. */
#define TWEAK_FBWIN_BASE 0xFFFF818000000000ULL
#define TWEAK_FBWIN_SIZE (1ULL << 30)
/* Ventoy memdisk window (PML4[260]): the in-memory copy of the image Ventoy
 * booted, wherever it is. */
#define TWEAK_RAMDISK_BASE 0xFFFF820000000000ULL
#define TWEAK_RAMDISK_SIZE (4ULL << 30)
#define TWEAK_IDENT_LIMIT (4ULL << 30)
/* RAM below this: page tables, the kernel heap and everything devices reach
 * (pmm_alloc, pmm_alloc_contig). RAM above it: programs' pages and the file
 * cache (pmm_alloc_any). */
#define TWEAK_PMM_MAX_PHYS (4ULL << 30)

#define TWEAK_VMM_PRESENT (1ULL << 0)
#define TWEAK_VMM_WRITE (1ULL << 1)
#define TWEAK_VMM_USER (1ULL << 2)
#define TWEAK_VMM_PWT (1ULL << 3)
#define TWEAK_VMM_PCD (1ULL << 4)
#define TWEAK_VMM_PS (1ULL << 7)
#define TWEAK_VMM_NX (1ULL << 63)
/* Software bit (ignored by the MMU): the leaf maps the shared zero page
 * read-only and becomes a private writable page at its first write. */
#define TWEAK_VMM_ZCOW (1ULL << 9)

/* User canonical half. Not an alias of the physical identity map. */
#define TWEAK_USER_LIMIT 0x0000800000000000ULL
#define TWEAK_USER_IMAGE 0x0000000000400000ULL
#define TWEAK_USER_STACK_TOP 0x0000000000800000ULL
#define TWEAK_USER_STACK_PAGES 16u
#define TWEAK_USER_MAP_BASE 0x0000000000A00000ULL
#define TWEAK_USER_MAP_LIMIT 0x0000000000C00000ULL

/* Selectors. STAR[63:48] is 0x28, so SYSRET uses SS 0x30 and CS 0x38. */
#define TWEAK_KERNEL_CS 0x08u
#define TWEAK_KERNEL_SS 0x10u
#define TWEAK_USER_SS 0x33u
#define TWEAK_USER_CS 0x3Bu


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
/* The HHDM always covers the low 4 GiB (RAM and holes alike: firmware MTRRs
 * make the holes uncached, and nothing touches them through this alias).
 * Above 4 GiB it covers RAM and ACPI regions only, up to one PML4 slot.
 * Device windows are never reached through it: see TWEAK_MMIO_BASE. */
#define TWEAK_HHDM_SIZE (4ULL << 30)
#define TWEAK_HHDM_MAX (512ULL << 30)
#define TWEAK_HEAP_BASE 0xFFFF808000000000ULL
#define TWEAK_HEAP_SIZE (64ULL << 20)
/* M7: register windows (LAPIC, IOAPIC, ECAM, IOMMU) mapped uncached, one
 * PML4 slot, created before any user address space copies the kernel half. */
#define TWEAK_MMIO_BASE 0xFFFF810000000000ULL
#define TWEAK_MMIO_SIZE (512ULL << 30)
#define TWEAK_IDENT_LIMIT (4ULL << 30)
/* The low bitmap; RAM above it is tracked by the high bitmap (pmm.c). */
#define TWEAK_PMM_MAX_PHYS (4ULL << 30)

#define TWEAK_VMM_PRESENT (1ULL << 0)
#define TWEAK_VMM_WRITE (1ULL << 1)
#define TWEAK_VMM_USER (1ULL << 2)
#define TWEAK_VMM_PS (1ULL << 7)
#define TWEAK_VMM_NX (1ULL << 63)
/* M7 cache modes, abstract (software-available bits 9 and 10); paging.c
 * turns them into PAT index bits at the leaf. Default is write-back. PAT is
 * programmed WB, WT, UC-, UC, WC, WT, UC-, UC: UC = PCD|PWT (index 3),
 * WC = PAT (index 4). */
#define TWEAK_VMM_WC (1ULL << 9)
#define TWEAK_VMM_UC (1ULL << 10)
#define TWEAK_VMM_CACHE_MASK (TWEAK_VMM_WC | TWEAK_VMM_UC)

/* User canonical half. Not an alias of the physical identity map.
 *
 * M6 widened the image window from 4 MiB to about 219 MiB so real programs
 * (TweakShell) fit: images load from TWEAK_USER_IMAGE up to the floor of
 * their stack, which ends at TWEAK_USER_STACK_TOP. A program sizes its
 * stack with PT_GNU_STACK (TWEAK_USER_STACK_PAGES when absent, at most
 * TWEAK_USER_STACK_MAX_PAGES). The legacy MAP/ANON window moved up to sit
 * directly above the stack; it keeps its 2 MiB size and its M1-M3 rules.
 * Everything from TWEAK_VM_DEFAULT up is VM_RESERVE territory (vm.h).
 */
#define TWEAK_USER_LIMIT 0x0000800000000000ULL
#define TWEAK_USER_IMAGE 0x0000000000400000ULL
#define TWEAK_USER_STACK_TOP 0x000000000E000000ULL
#define TWEAK_USER_STACK_PAGES 16u
#define TWEAK_USER_STACK_MAX_PAGES 2048u /* 8 MiB */
#define TWEAK_USER_MAP_BASE 0x000000000E000000ULL
#define TWEAK_USER_MAP_LIMIT 0x000000000E200000ULL

/* Selectors. STAR[63:48] is 0x28, so SYSRET uses SS 0x30 and CS 0x38. */
#define TWEAK_KERNEL_CS 0x08u
#define TWEAK_KERNEL_SS 0x10u
#define TWEAK_USER_SS 0x33u
#define TWEAK_USER_CS 0x3Bu


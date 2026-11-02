#pragma once

#include "tweak/types.h"

/* M7: device handles (docs/DRIVERS.md, step 4). Kernel-only: it uses the
 * PCI, IOMMU and APIC layers. syscall.c forwards syscalls 81-88 here. */

struct Process;

#define DEVICE_CAP 8u
#define DEVICE_DMA_MAX 16u
#define DEVICE_IRQ_MAX 32u
#define DEVICE_VEC_FIRST 0x50u
#define DEVICE_VEC_LAST 0xEFu

void device_init(void);
i64 device_syscall(struct Process *p, u64 num, u64 a0, u64 a1, u64 a2, u64 a3);
/* Claimed devices, bound vectors and DMA buffers alive (acceptance). */
u32 device_live_count(void);

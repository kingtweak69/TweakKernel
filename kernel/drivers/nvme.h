#pragma once

#include "tweak/types.h"

/* Probes PCI for NVMe controllers and registers namespace 1 of each as a
 * block device. Must run before the first user address space is created
 * (it populates the kernel MMIO window). Returns the controller count. */
u32 nvme_init(void);

#pragma once

#include "tweak/types.h"

/* Probes PCI for VirtIO disks (virtio-scsi and virtio-blk, modern or
 * legacy transport) and registers each as a block device. Like nvme_init,
 * it must run before the first user address space exists. Returns the
 * number of disks registered. */
u32 virtio_disk_init(void);

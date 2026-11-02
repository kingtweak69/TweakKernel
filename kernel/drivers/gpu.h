#pragma once

#include "tweak/types.h"

/* GPU survey (0.17.0): finds the display controllers, logs what they are,
 * and for AMD GPUs reads the IP discovery table (tweak/amdip.h) so the log
 * says which hardware blocks and versions the chip has. Read-only: the
 * firmware's display keeps running. Boot time only (it maps registers
 * into the kernel MMIO window). `fb_phys` (the firmware's framebuffer) tells which
 * GPU drives the screen. Returns the number of display controllers. */
u32 gpu_survey(u64 fb_phys);

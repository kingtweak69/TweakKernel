#pragma once

#include "tweak/types.h"

/* Finds every xHCI controller (up to 4), takes each from the firmware, resets it
 * and brings up the boot keyboards and mice on its root ports. Must run
 * before the first user address space is created (it maps registers into
 * the kernel MMIO window). Returns 1 when a controller is running. */
u32 xhci_init(void);
/* Drains the event ring: input reports to the HID decoder. Called from the
 * timer tick; does nothing until xhci_init has finished. */
void xhci_poll(void);
/* Boot: waits (up to max_ticks, with the tick running xhci_poll) until the
 * devices present at boot are set up, then logs what was found. */
void xhci_settle(u64 max_ticks);
/* What enumeration found (for the boot report). */
void xhci_counts(u32 *devices, u32 *keyboards, u32 *mice, u32 *hubs);
/* M16: sets up the USB mass storage devices found at boot and registers
 * each as a block device; returns how many. */
u32 xhci_storage_start(void);

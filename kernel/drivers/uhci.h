#pragma once

#include "tweak/types.h"

/* UHCI (USB 1.1) host controllers, 0.20.2: the USB a KVM VPS usually has
 * (libvirt gives a "pc" machine a PIIX3 UHCI controller), and on it the
 * USB tablet a VNC console moves. A tablet reports absolute positions, so
 * the pointer is exactly where the viewer's cursor is; a PS/2 mouse only
 * reports motion and drifts away from it.
 *
 * Scope: HID devices on the root ports, found at boot: tablets and mice
 * (read through their report descriptors) and boot keyboards. No hubs,
 * storage or hot plug. Polled from the timer tick; no interrupts. */

/* Finds the UHCI controllers (up to 4), resets them and sets up the HID
 * devices on their root ports. Returns how many devices it set up. */
u32 uhci_init(void);
/* Reads finished interrupt transfers into the HID decoder and re-arms
 * them. Called from the timer tick; nothing before uhci_init. */
void uhci_poll(void);
/* What uhci_init found (the boot report and INPUT_INFO). */
void uhci_counts(u32 *keyboards, u32 *mice, u32 *tablets);

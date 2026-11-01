#pragma once

#include "tweak/types.h"

/* i8042 PS/2 keyboard (M8). Scancode set 1 (controller translation on),
 * IRQ1, mapped to USB HID usages and fed to the kernel input queue.
 * Returns 0 when a controller answered. */
int ps2_init(void);
/* From the timer tick: reads keyboard bytes the interrupt did not. */
void ps2_poll(void);
void ps2_counters(u32 *present, u32 *irqs, u32 *bytes);
/* Pure decoder, also used by the host tests: feeds one byte from the
 * controller and returns a HID usage (0 if none yet) and press state. */
u16 ps2_decode(u8 byte, int *pressed);

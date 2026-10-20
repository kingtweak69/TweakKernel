#pragma once

#include "tweak/types.h"

/* PS/2 keyboard on the 8042 controller, IRQ1 (vector 33). Returns 0 when a
 * controller answered and the keyboard port is enabled. */
int ps2_init(void);

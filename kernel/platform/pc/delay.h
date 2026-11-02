#pragma once

#include "tweak/types.h"

/* M7: busy-wait delays from the TSC, calibrated once against the system
 * tick at boot (interrupts on). Kernel code that must wait with interrupts
 * masked (function-level reset needs 100 ms) uses these. Before
 * calibration, or on a CPU without an invariant TSC, a conservative
 * fallback assumes 4 GHz. */
void tsc_calibrate(void);
u64 tsc_khz(void);
void udelay(u64 us);

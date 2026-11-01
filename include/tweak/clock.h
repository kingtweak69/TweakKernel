#pragma once

#include "tweak/types.h"

/* Wall-clock time (M9): the RTC reading taken at boot plus elapsed ticks.
 * 0 when no clock was readable. Used for TweakFS timestamps. */
void clock_set_boot(u64 epoch_seconds);
u64 clock_now(void);
/* The same in nanoseconds (tick resolution, 10 ms); 0 when unknown (M15). */
u64 clock_now_ns(void);

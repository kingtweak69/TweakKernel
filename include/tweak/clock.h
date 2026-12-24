#pragma once

#include "tweak/types.h"

/* Wall-clock time (M9): the RTC reading taken at boot plus the time since.
 * 0 when no clock was readable. Used for TweakFS timestamps. */
void clock_set_boot(u64 epoch_seconds);
u64 clock_now(void);
/* The same in nanoseconds (timer_now_ns resolution); 0 when unknown (M15). */
u64 clock_now_ns(void);
/* Moves the wall clock by `delta` seconds (0.20.0, CLOCK_ADJUST): for a
 * hardware clock that holds local time, as Windows keeps it. Returns 0, or
 * -1 when there is no clock or the result would be before 1970. */
int clock_adjust(i64 delta);

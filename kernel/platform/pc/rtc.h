#pragma once

#include "tweak/types.h"

/* CMOS real-time clock (M9): read once at boot. Wall-clock time afterwards
 * is that reading plus the tick count. Returns 0 when the clock is
 * unreadable or implausible. */
u64 rtc_read_epoch(void);
/* Days-from-civil, exposed for the host tests. */
u64 rtc_to_epoch(u32 year, u32 mon, u32 day, u32 h, u32 m, u32 s);

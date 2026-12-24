#pragma once

#include "tweak/types.h"

void timer_on_tick(void);
/* A function the tick calls after counting (interrupt context, so it must
 * be short): device polling. One hook; 0 removes it. */
void timer_set_hook(void (*fn)(void));
u64 timer_ticks(void);
/* Nanoseconds since boot (interrupts off). Whole ticks until
 * timer_calibrate has measured the processor's counter. */
u64 timer_now_ns(void);
/* Measures the time-stamp counter against the tick (about 60 ms, interrupts
 * on); returns its rate in MHz, 0 when that failed. */
u32 timer_calibrate(void);
u64 timer_tsc(void);
/* The arithmetic (host tests). */
u64 timer_scale(u64 cycles, u64 mult);
u64 timer_rate(u64 cycles, u32 at0, u32 at1, u32 period, u64 rate);
/* The timer chip's counter (pit.c): counts passed in its current period,
 * and the period in counts of 1/1193182 s. */
u32 pit_sample(u64 *tsc);
u32 pit_period(void);
/* Spins until `need` ticks have arrived or returns -1 on timeout. */
int timer_wait_ticks(u64 need, u64 spin_cap);

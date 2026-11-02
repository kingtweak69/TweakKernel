#pragma once

#include "tweak/types.h"

void timer_on_tick(void);
/* A function the tick calls after counting (interrupt context, so it must
 * be short): device polling. One hook; 0 removes it. */
void timer_set_hook(void (*fn)(void));
u64 timer_ticks(void);
/* Spins until `need` ticks have arrived or returns -1 on timeout. */
int timer_wait_ticks(u64 need, u64 spin_cap);

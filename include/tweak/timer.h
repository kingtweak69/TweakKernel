#pragma once

#include "tweak/types.h"

void timer_on_tick(void);
u64 timer_ticks(void);
/* Spins until `need` ticks have arrived or returns -1 on timeout. */
int timer_wait_ticks(u64 need, u64 spin_cap);

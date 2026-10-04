#include "tweak/timer.h"
#include "tweak/arch.h"

static volatile u64 g_ticks;

void timer_on_tick(void) {
    g_ticks++;
}

u64 timer_ticks(void) {
    return g_ticks;
}

int timer_wait_ticks(u64 need, u64 spin_cap) {
    u64 start = g_ticks;
    for (u64 i = 0; i < spin_cap; i++) {
        if (g_ticks - start >= need) {
            return 0;
        }
        arch_pause();
    }
    return (g_ticks - start >= need) ? 0 : -1;
}

#include "tweak/clock.h"

#include "tweak/timer.h"

#define HZ 100u

static u64 g_boot_epoch;
static u64 g_boot_ticks;

void clock_set_boot(u64 epoch_seconds) {
    g_boot_epoch = epoch_seconds;
    g_boot_ticks = timer_ticks();
}

u64 clock_now_ns(void) {
    if (!g_boot_epoch) {
        return 0;
    }
    return g_boot_epoch * 1000000000ull + (timer_ticks() - g_boot_ticks) * (1000000000ull / HZ);
}

int clock_adjust(i64 delta) {
    if (!g_boot_epoch || (delta < 0 && (u64)(-delta) >= g_boot_epoch)) {
        return -1;
    }
    g_boot_epoch = (u64)((i64)g_boot_epoch + delta);
    return 0;
}

u64 clock_now(void) {
    return g_boot_epoch ? g_boot_epoch + (timer_ticks() - g_boot_ticks) / HZ : 0;
}

#include "tweak/clock.h"

#include "tweak/timer.h"

static u64 g_boot_epoch;
static u64 g_boot_ns; /* timer_now_ns() then */

void clock_set_boot(u64 epoch_seconds) {
    g_boot_epoch = epoch_seconds;
    g_boot_ns = timer_now_ns();
}

u64 clock_now_ns(void) {
    if (!g_boot_epoch) {
        return 0;
    }
    return g_boot_epoch * 1000000000ull + (timer_now_ns() - g_boot_ns);
}

int clock_adjust(i64 delta) {
    if (!g_boot_epoch || (delta < 0 && (u64)(-delta) >= g_boot_epoch)) {
        return -1;
    }
    g_boot_epoch = (u64)((i64)g_boot_epoch + delta);
    return 0;
}

u64 clock_now(void) {
    return g_boot_epoch ? g_boot_epoch + (timer_now_ns() - g_boot_ns) / 1000000000ull : 0;
}

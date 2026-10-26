#include "tweak/clock.h"

#include "tweak/timer.h"

#define HZ 100u

static u64 g_boot_epoch;
static u64 g_boot_ticks;

void clock_set_boot(u64 epoch_seconds) {
    g_boot_epoch = epoch_seconds;
    g_boot_ticks = timer_ticks();
}

u64 clock_now(void) {
    return g_boot_epoch ? g_boot_epoch + (timer_ticks() - g_boot_ticks) / HZ : 0;
}

#include "kernel/platform/pc/delay.h"
#include "tweak/arch.h"
#include "tweak/console.h"
#include "tweak/timer.h"

static u64 g_khz;

static u64 rdtsc(void) {
    u32 lo, hi;
    __asm__ volatile("lfence; rdtsc" : "=a"(lo), "=d"(hi)::"memory");
    return ((u64)hi << 32) | lo;
}

void tsc_calibrate(void) {
    /* Five 10 ms ticks, measured from a tick edge. */
    u64 t = timer_ticks();
    for (u64 spin = 0; timer_ticks() == t && spin < 2000000000ULL; spin++) {
        arch_pause();
    }
    u64 a = rdtsc();
    u64 start = timer_ticks();
    for (u64 spin = 0; timer_ticks() - start < 5 && spin < 4000000000ULL; spin++) {
        arch_pause();
    }
    u64 b = rdtsc();
    u64 ticks = timer_ticks() - start;
    if (ticks == 0 || b <= a) {
        klog("tsc: calibration failed, assuming 4 GHz\n");
        return;
    }
    g_khz = (b - a) / (ticks * 10);
    klog("tsc: %u MHz\n", (unsigned)(g_khz / 1000));
}

u64 tsc_khz(void) {
    return g_khz;
}

void udelay(u64 us) {
    u64 khz = g_khz ? g_khz : 4000000;
    u64 end = rdtsc() + us * khz / 1000;
    while (rdtsc() < end) {
        arch_pause();
    }
}

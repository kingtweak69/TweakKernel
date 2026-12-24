/* The nanosecond clock's arithmetic and calibration against a simulated
 * timer chip (kernel/core/timer.c). */
#include <stdio.h>
#include "tweak/arch.h"
#include "tweak/timer.h"

static u64 g_sim_tsc = 5000;
static u64 g_mhz10; /* processor counter, in units of 0.1 MHz */
#define PERIOD 11931u
static int g_checks, g_failed;
#define CHECK(x) do { g_checks++; if (!(x)) { g_failed++; printf("FAILED line %d: %s\n", __LINE__, #x); } } while (0)

void arch_cli(void) {}
void arch_sti(void) {}
void arch_pause(void) { g_sim_tsc += 3000; }
u32 pit_period(void) { return PERIOD; }
static u64 counts(void) { return (u64)((unsigned __int128)g_sim_tsc * 11931820 / (g_mhz10 * 1000000)); }
u32 pit_sample(u64 *tsc) {
    g_sim_tsc += 40000;
    *tsc = g_sim_tsc;
    return (u32)(counts() % PERIOD);
}
#define timer_tsc sim_tsc
static u64 sim_tsc(void) { return g_sim_tsc += 30; }
#include "../kernel/core/timer.c"

int main(void) {
    CHECK(timer_scale(1000, 1ull << 32) == 1000 && timer_scale(3, 1ull << 31) == 1);
    CHECK(timer_scale(123456789012345ull, 1ull << 30) == 123456789012345ull / 4);
    static const u64 speeds[] = {10000, 24519, 33000, 57001};
    for (int i = 0; i < 4; i++) {
        g_mhz10 = speeds[i];
        g_clk.mult = 0, g_clk.refined = 0;
        g_ticks = 4;
        CHECK(timer_now_ns() == 40000000ull); /* ticks before it is measured */
        const u32 mhz = timer_calibrate();
        CHECK(mhz + 2 > speeds[i] / 10 && mhz < speeds[i] / 10 + 2);
        u64 a = timer_now_ns();
        CHECK(a >= 40000000ull && a < 41000000ull);
        g_sim_tsc += speeds[i] * 100000; /* one second */
        u64 b = timer_now_ns();
        CHECK(b - a > 999900000ull && b - a < 1000100000ull);
        /* ten seconds on, with ticks lost: refined, and never backwards */
        g_sim_tsc += speeds[i] * 100000 * 12;
        u64 before = timer_now_ns();
        g_ticks += 999;
        clk_tick();
        CHECK(!g_clk.refined);
        g_ticks++;
        clk_tick();
        CHECK(g_clk.refined && timer_now_ns() >= before);
        a = timer_now_ns();
        g_sim_tsc += speeds[i] * 100000 * 100;
        b = timer_now_ns();
        CHECK(b - a > 99999000000ull && b - a < 100001000000ull); /* 10 ppm */
    }
    printf("timer: %d checks, %d failed\n", g_checks, g_failed);
    return g_failed != 0;
}

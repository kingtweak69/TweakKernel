#include "tweak/timer.h"
#include "tweak/arch.h"

#define TICK_NS 10000000ull /* the PIT at 100 Hz */
#define PIT_HZ_IN 1193182ull

static volatile u64 g_ticks;

/* Nanoseconds since boot from the processor's time-stamp counter: the tick
 * alone moves in steps of 10 ms, and a virtual machine loses ticks. The rate
 * comes from the timer chip's own counter, read directly, so late or lost
 * interrupts do not matter: over about 60 ms at boot, then once more over
 * ten seconds. */
static struct {
    u64 tsc, ns; /* the anchor */
    u64 mult;    /* ns per cycle << 32; 0 = not measured, ticks only */
    u64 from_tsc;
    u32 from_at, refined;
    u64 refine_tick;
} g_clk;

static void (*volatile g_hook)(void);

#ifndef timer_tsc /* the host test has its own */
u64 timer_tsc(void) {
    u32 lo, hi;
    __asm__ volatile("lfence; rdtsc" : "=a"(lo), "=d"(hi));
    return ((u64)hi << 32) | lo;
}
#endif

u64 timer_scale(u64 cycles, u64 mult) {
    const u64 ch = cycles >> 32, cl = cycles & 0xFFFFFFFFull, ml = mult & 0xFFFFFFFFull;
    return ch * mult + cl * (mult >> 32) + ((cl * ml) >> 32);
}

/* The better rate, given the chip's counter at two moments: `rate` (good to
 * a few percent of a period over the span) tells how many whole periods
 * passed between them. 0 when the span is too short. */
u64 timer_rate(u64 cycles, u32 at0, u32 at1, u32 period, u64 rate) {
    const u64 est = timer_scale(cycles, rate) * PIT_HZ_IN / 1000000000ull; /* chip counts */
    const u64 phase = at1 >= at0 ? at1 - at0 : at1 + period - at0;
    const u64 whole = est + period / 2 > phase ? (est + period / 2 - phase) / period : 0;
    const u64 counts = whole * period + phase;
    if (!counts || !cycles) {
        return 0;
    }
    /* ((counts / PIT_HZ_IN) s in ns << 32) / cycles, in steps that fit. */
    const u64 ns = counts * 1000000000ull / PIT_HZ_IN;
    u64 q = ns / cycles, r = ns % cycles;
    for (int i = 0; i < 32; i++) {
        r <<= 1;
        q <<= 1;
        if (r >= cycles) {
            r -= cycles;
            q |= 1;
        }
    }
    return q;
}

/* Interrupts must be off (system calls, the tick). */
u64 timer_now_ns(void) {
    if (!g_clk.mult) {
        return g_ticks * TICK_NS;
    }
    const u64 t = timer_tsc();
    return t < g_clk.tsc ? g_clk.ns : g_clk.ns + timer_scale(t - g_clk.tsc, g_clk.mult);
}

static void clk_set_rate(u64 mult) {
    g_clk.ns = timer_now_ns();
    g_clk.tsc = timer_tsc();
    g_clk.mult = mult;
}

/* Called on every tick, after counting it. */
static void clk_tick(void) {
    if (g_clk.refined || !g_clk.mult || g_ticks < g_clk.refine_tick) {
        return;
    }
    g_clk.refined = 1;
    u64 t;
    const u32 at = pit_sample(&t);
    const u64 r = timer_rate(t - g_clk.from_tsc, g_clk.from_at, at, pit_period(), g_clk.mult);
    /* A correction of more than half a percent is not one. */
    const u64 d = r > g_clk.mult ? r - g_clk.mult : g_clk.mult - r;
    if (d < g_clk.mult / 200) {
        clk_set_rate(r);
    }
}

u32 timer_calibrate(void) {
    arch_cli();
    u64 t0, t1;
    /* Inside one period first: wait for a new one, then most of it. */
    u32 a0 = pit_sample(&t0);
    for (u32 i = 0; i < 100000 && a0 > pit_period() / 8; i++) {
        a0 = pit_sample(&t0);
    }
    u32 a1 = a0;
    for (u32 i = 0; i < 100000 && a1 >= a0 && a1 < pit_period() * 3 / 4; i++) {
        a1 = pit_sample(&t1);
    }
    u64 rate = 0;
    if (a1 > a0 && t1 > t0) {
        const u64 ns = (u64)(a1 - a0) * 1000000000ull / PIT_HZ_IN;
        rate = (ns << 32) / (t1 - t0);
    }
    if (rate) {
        /* Then over 60 ms, counting periods with that rate. */
        u64 t2;
        do {
            arch_pause();
        } while (timer_scale(timer_tsc() - t0, rate) < 60000000ull);
        const u32 a2 = pit_sample(&t2);
        const u64 better = timer_rate(t2 - t0, a0, a2, pit_period(), rate);
        const u64 d = better > rate ? better - rate : rate - better;
        rate = better && d < rate / 20 ? better : rate;
        clk_set_rate(rate);
        g_clk.from_tsc = t0;
        g_clk.from_at = a0;
        g_clk.refine_tick = g_ticks + 1000;
    }
    arch_sti();
    return rate ? (u32)((1000ull << 32) / rate) : 0; /* MHz */
}

void timer_on_tick(void) {
    g_ticks++;
    clk_tick();
    void (*fn)(void) = g_hook;
    if (fn) {
        fn();
    }
}

void timer_set_hook(void (*fn)(void)) {
    g_hook = fn;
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

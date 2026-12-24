#include "tweak/arch.h"
#include "tweak/timer.h"
#include "kernel/platform/pc/pic.h"
#include "kernel/platform/pc/uart.h"

#define PIT_CH0 0x40
#define PIT_CMD 0x43
#define PIT_HZ_IN 1193182u

static u32 g_div;

static void pit_irq(u8 vector) {
    (void)vector;
    timer_on_tick();
    uart_drain();
    pic_eoi(0);
}

/* The counter's place inside its period with the time-stamp counter at that
 * moment (the tightest of a few tries; interrupts off). The chip counts on
 * whether or not its interrupts arrive in time. */
u32 pit_sample(u64 *tsc) {
    u64 best = ~0ull;
    u32 at = 0;
    for (int i = 0; i < 12; i++) {
        const u64 a = timer_tsc();
        arch_outb(PIT_CMD, 0x00); /* latch channel 0 */
        const u64 b = timer_tsc();
        u32 c = arch_inb(PIT_CH0);
        c |= (u32)arch_inb(PIT_CH0) << 8;
        if (b - a < best) {
            best = b - a;
            *tsc = a + (b - a) / 2;
            at = c > g_div ? 0 : g_div - c;
        }
    }
    return at;
}

u32 pit_period(void) {
    return g_div;
}

void pit_init(u32 hz) {
    if (hz == 0) {
        hz = 100;
    }
    u32 div = PIT_HZ_IN / hz;
    if (div == 0) {
        div = 1;
    }
    if (div > 65535) {
        div = 65535;
    }
    g_div = div;
    arch_outb(PIT_CMD, 0x34); /* rate generator: counts div..1 once a tick */
    arch_outb(PIT_CH0, (u8)(div & 0xFF));
    arch_outb(PIT_CH0, (u8)((div >> 8) & 0xFF));
    arch_irq_install(32, pit_irq);
    u8 mask = arch_inb(0x21);
    arch_outb(0x21, (u8)(mask & ~0x01));
}

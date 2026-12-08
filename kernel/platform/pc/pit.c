#include "tweak/arch.h"
#include "tweak/timer.h"
#include "kernel/platform/pc/pic.h"
#include "kernel/platform/pc/uart.h"

#define PIT_CH0 0x40
#define PIT_CMD 0x43
#define PIT_HZ_IN 1193182u

static void pit_irq(u8 vector) {
    (void)vector;
    timer_on_tick();
    uart_drain();
    pic_eoi(0);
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
    arch_outb(PIT_CMD, 0x36);
    arch_outb(PIT_CH0, (u8)(div & 0xFF));
    arch_outb(PIT_CH0, (u8)((div >> 8) & 0xFF));
    arch_irq_install(32, pit_irq);
    u8 mask = arch_inb(0x21);
    arch_outb(0x21, (u8)(mask & ~0x01));
}

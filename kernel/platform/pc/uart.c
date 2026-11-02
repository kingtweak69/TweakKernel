#include "tweak/arch.h"

#define COM1 0x3F8

/* Laptops rarely have COM1, and an absent port may never read "ready":
 * detect it once with the scratch register, then skip it entirely. */
static int g_present;

void uart_init(void) {
    arch_outb(COM1 + 7, 0xA5);
    if (arch_inb(COM1 + 7) != 0xA5) {
        return;
    }
    arch_outb(COM1 + 7, 0x5A);
    if (arch_inb(COM1 + 7) != 0x5A) {
        return;
    }
    g_present = 1;
    arch_outb(COM1 + 1, 0x00);
    arch_outb(COM1 + 3, 0x80);
    arch_outb(COM1 + 0, 0x03);
    arch_outb(COM1 + 1, 0x00);
    arch_outb(COM1 + 3, 0x03);
    arch_outb(COM1 + 2, 0xC7);
    arch_outb(COM1 + 4, 0x0B);
}

static int uart_tx_ready(void) {
    return (arch_inb(COM1 + 5) & 0x20) != 0;
}

void uart_putc(char c) {
    if (g_present) {
        for (u32 spins = 0; spins < 100000 && !uart_tx_ready(); spins++) {
            arch_pause();
        }
        arch_outb(COM1, (u8)c);
    }
    /* QEMU isa-debugcon mirror. Real COM1 above is the diagnostic device. */
    arch_outb(0xE9, (u8)c);
}

void uart_write(const char *s, u64 n) {
    for (u64 i = 0; i < n; i++) {
        if (s[i] == '\n') {
            uart_putc('\r');
        }
        uart_putc(s[i]);
    }
}

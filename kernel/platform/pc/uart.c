#include "tweak/arch.h"

#define COM1 0x3F8

/* Used only when present: most laptops have no COM1, and a chipset UART
 * that is switched off can report "never ready" forever. */
static int g_uart;

void uart_init(void) {
    arch_outb(COM1 + 7, 0x5A);
    if (arch_inb(COM1 + 7) != 0x5A || arch_inb(COM1 + 5) == 0xFF) {
        g_uart = 0;
        return;
    }
    g_uart = 1;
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
    if (g_uart) {
        u32 spins = 0;
        while (spins < 100000 && !uart_tx_ready()) {
            arch_pause();
            spins++;
        }
        if (spins == 100000) {
            g_uart = 0; /* never became ready: stop waiting on it */
        } else {
            arch_outb(COM1, (u8)c);
        }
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

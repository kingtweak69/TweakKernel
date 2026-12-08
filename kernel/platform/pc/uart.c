#include "tweak/arch.h"

#define COM1 0x3F8

/* Laptops rarely have COM1, and an absent port may never read "ready":
 * detect it once with the scratch register, then skip it entirely. */
static int g_present;
static int g_debugcon; /* QEMU isa-debugcon at 0xE9 (it reads back 0xE9) */

void uart_init(void) {
    g_debugcon = arch_inb(0xE9) == 0xE9;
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

/* Output waits in a ring and goes to the port as fast as it takes it: when
 * the transmitter is empty, its 16-byte FIFO is filled; the timer tick and
 * each new character keep it going. The CPU never spins on the port (on a
 * VPS every port access is an emulated one, and a waiting serial console
 * used to cost a large share of the CPU). uart_flush waits it out (panic). */
#define TX_RING 65536u
static char g_tx[TX_RING];
static u64 g_tx_head, g_tx_tail; /* head: next to send; tail: next free */

void uart_drain(void) {
    if (!g_present) {
        g_tx_head = g_tx_tail;
        return;
    }
    if (g_tx_head == g_tx_tail || !uart_tx_ready()) {
        return;
    }
    for (int i = 0; i < 16 && g_tx_head != g_tx_tail; i++) {
        arch_outb(COM1, (u8)g_tx[g_tx_head % TX_RING]);
        g_tx_head++;
    }
}

void uart_flush(void) {
    for (u32 spins = 0; g_present && g_tx_head != g_tx_tail && spins < 10000000; spins++) {
        if (uart_tx_ready()) {
            uart_drain();
        } else {
            arch_pause();
        }
    }
}

void uart_putc(char c) {
    if (g_debugcon) {
        arch_outb(0xE9, (u8)c);
    }
    if (!g_present) {
        return;
    }
    if (g_tx_tail - g_tx_head >= TX_RING) {
        g_tx_head++; /* full: the oldest character goes */
    }
    g_tx[g_tx_tail % TX_RING] = c;
    g_tx_tail++;
    if (c == '\n' || g_tx_tail - g_tx_head >= 16) {
        uart_drain();
    }
}

void uart_write(const char *s, u64 n) {
    for (u64 i = 0; i < n; i++) {
        if (s[i] == '\n') {
            uart_putc('\r');
        }
        uart_putc(s[i]);
    }
}

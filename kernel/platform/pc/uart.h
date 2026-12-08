#pragma once

#include "tweak/types.h"

void uart_init(void);
void uart_putc(char c);
void uart_write(const char *s, u64 n);
/* Feeds the port what it can take now (timer tick); uart_flush waits until
 * everything is out (panic, reboot). */
void uart_drain(void);
void uart_flush(void);

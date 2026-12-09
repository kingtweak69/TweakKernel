#pragma once

#include "tweak/types.h"

void uart_init(void);
void uart_putc(char c);
void uart_write(const char *s, u64 n);
/* Output is written at once; these remain for callers (timer tick, panic,
 * reboot, halt) and do nothing. */
void uart_drain(void);
void uart_flush(void);

#pragma once

#include "tweak/types.h"

void uart_init(void);
void uart_putc(char c);
void uart_write(const char *s, u64 n);

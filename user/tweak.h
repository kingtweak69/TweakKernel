#pragma once

long tweak_write(const char *buf, unsigned long len);
long tweak_yield(void);
void tweak_exit(long status);
long tweak_map(unsigned long len);
long tweak_handle(long id);
unsigned long tweak_ticks(void);
long tweak_call(unsigned long number);

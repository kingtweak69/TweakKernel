#pragma once

#include "tweak/bootinfo.h"

void console_init(const FbInfo *fb);
void console_write(const char *s, u64 n);
void klog(const char *fmt, ...);
void klog_hex_dump_line(const char *label, u64 value);

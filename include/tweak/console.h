#pragma once

#include "tweak/bootinfo.h"

void console_init(const FbInfo *fb);
void console_write(const char *s, u64 n);
void klog(const char *fmt, ...);
void klog_hex_dump_line(const char *label, u64 value);

/* The kernel log ring (0.17.0): the last TWEAK_KLOG_RING bytes written to
 * the console (kernel lines and programs' DEBUG output), without CRs.
 * Gives the newest `cap` bytes (at most the ring) as two pieces in order:
 * *a then *b (*nb may be 0). */
#define TWEAK_KLOG_RING (64u * 1024u)
void klog_segments(u64 cap, const char **a, u64 *na, const char **b, u64 *nb);

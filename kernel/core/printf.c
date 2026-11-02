#include "tweak/console.h"

#include <stdarg.h>

#include "kernel/core/fbcon.h"
#include "kernel/platform/pc/uart.h"

static char g_ring[TWEAK_KLOG_RING];
static u64 g_ring_total;

static void putc_both(char c) {
    uart_putc(c);
    fbcon_putc(c);
    if (c != '\r') {
        g_ring[g_ring_total % TWEAK_KLOG_RING] = c;
        g_ring_total++;
    }
}

void klog_segments(u64 cap, const char **a, u64 *na, const char **b, u64 *nb) {
    u64 n = g_ring_total < TWEAK_KLOG_RING ? g_ring_total : TWEAK_KLOG_RING;
    if (cap < n) {
        n = cap;
    }
    const u64 start = (g_ring_total - n) % TWEAK_KLOG_RING;
    const u64 first = TWEAK_KLOG_RING - start < n ? TWEAK_KLOG_RING - start : n;
    *a = g_ring + start;
    *na = first;
    *b = g_ring;
    *nb = n - first;
}

void console_init(const FbInfo *fb) {
    uart_init();
    fbcon_init(fb);
}

void console_write(const char *s, u64 n) {
    for (u64 i = 0; i < n; i++) {
        if (s[i] == '\n') {
            putc_both('\r');
        }
        putc_both(s[i]);
    }
}

static void puts_raw(const char *s) {
    while (*s) {
        putc_both(*s++);
    }
}

static void put_u64(u64 value, unsigned base, int width, int zero) {
    char tmp[32];
    const char *digits = "0123456789abcdef";
    int n = 0;
    if (value == 0) {
        tmp[n++] = '0';
    } else {
        while (value) {
            tmp[n++] = digits[value % base];
            value /= base;
        }
    }
    while (width > n) {
        putc_both(zero ? '0' : ' ');
        width--;
    }
    while (n > 0) {
        putc_both(tmp[--n]);
    }
}

static void vklog(const char *fmt, va_list ap) {
    for (const char *p = fmt; *p; p++) {
        if (*p != '%') {
            if (*p == '\n') {
                putc_both('\r');
            }
            putc_both(*p);
            continue;
        }
        p++;
        int zero = 0;
        int width = 0;
        if (*p == '0') {
            zero = 1;
            p++;
        }
        while (*p >= '0' && *p <= '9') {
            width = width * 10 + (*p - '0');
            p++;
        }
        if (*p == 'l') {
            p++;
            if (*p == 'l') {
                p++;
            }
        }
        switch (*p) {
        case 'c':
            putc_both((char)va_arg(ap, int));
            break;
        case 's': {
            const char *s = va_arg(ap, const char *);
            puts_raw(s ? s : "(null)");
            break;
        }
        case 'd': {
            int v = va_arg(ap, int);
            if (v < 0) {
                putc_both('-');
                put_u64((u64)(-(i64)v), 10, width, zero);
            } else {
                put_u64((u64)v, 10, width, zero);
            }
            break;
        }
        case 'u':
            put_u64(va_arg(ap, u64), 10, width, zero);
            break;
        case 'x':
            put_u64(va_arg(ap, u64), 16, width, zero);
            break;
        case 'p':
            puts_raw("0x");
            put_u64((u64)va_arg(ap, void *), 16, 16, 1);
            break;
        case '%':
            putc_both('%');
            break;
        case 0:
            return;
        default:
            putc_both('%');
            putc_both(*p);
            break;
        }
    }
}

void klog(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vklog(fmt, ap);
    va_end(ap);
}

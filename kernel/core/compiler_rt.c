#include "tweak/string.h"

void *memcpy(void *dst, const void *src, unsigned long n) {
    return tweak_memcpy(dst, src, n);
}

void *memset(void *dst, int c, unsigned long n) {
    return tweak_memset(dst, c, n);
}

void *memmove(void *dst, const void *src, unsigned long n) {
    u8 *d = dst;
    const u8 *s = src;
    if (d == s || n == 0) {
        return dst;
    }
    if (d < s) {
        return tweak_memcpy(d, s, n);
    }
    for (unsigned long i = n; i > 0; i--) {
        d[i - 1] = s[i - 1];
    }
    return dst;
}

int memcmp(const void *a, const void *b, unsigned long n) {
    return tweak_memcmp(a, b, n);
}

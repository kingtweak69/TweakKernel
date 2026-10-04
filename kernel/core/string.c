#include "tweak/string.h"

void *tweak_memcpy(void *dst, const void *src, u64 n) {
    u8 *d = dst;
    const u8 *s = src;
    for (u64 i = 0; i < n; i++) {
        d[i] = s[i];
    }
    return dst;
}

void *tweak_memset(void *dst, int c, u64 n) {
    u8 *d = dst;
    for (u64 i = 0; i < n; i++) {
        d[i] = (u8)c;
    }
    return dst;
}

int tweak_memcmp(const void *a, const void *b, u64 n) {
    const u8 *x = a;
    const u8 *y = b;
    for (u64 i = 0; i < n; i++) {
        if (x[i] != y[i]) {
            return (int)x[i] - (int)y[i];
        }
    }
    return 0;
}

u64 tweak_strlen(const char *s) {
    u64 n = 0;
    while (s[n] != 0) {
        n++;
    }
    return n;
}

int tweak_strcmp(const char *a, const char *b) {
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return (int)(u8)*a - (int)(u8)*b;
}

void tweak_strcpy(char *dst, const char *src, u64 cap) {
    if (cap == 0) {
        return;
    }
    u64 i = 0;
    for (; i + 1 < cap && src[i] != 0; i++) {
        dst[i] = src[i];
    }
    dst[i] = 0;
}

/* Compiler-emitted calls from freestanding kernel code. Host tests link libc
 * instead and do not compile this translation unit's aliases... they do, if
 * this file is linked. Keep aliases here; host tests compile string.c and
 * must not also pull a second memcpy. Host tests are built -fno-builtin and
 * we provide the symbols. libc is still linked for the test harness, so do
 * NOT define memcpy in this file. Kernel objects that need memcpy go through
 * compiler_rt.c.
 */

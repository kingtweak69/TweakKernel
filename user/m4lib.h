#pragma once
#include "tweak.h"

/* Shared helpers for the single-translation-unit M4 workloads. */

#define RW (TWEAK_PROT_READ | TWEAK_PROT_WRITE)
#define RX (TWEAK_PROT_READ | TWEAK_PROT_EXEC)
#define RO TWEAK_PROT_READ
/* The legacy MAP/ANON window base (include/tweak/layout.h; moved in M6). */
#define LEGACY_MAP_BASE 0x0E000000UL
#define CHECK(c) do { if (!(c)) m4_fail(__LINE__); } while (0)

/* GCC may lower loops to these even when freestanding. */
__attribute__((used)) void *memset(void *dst, int c, unsigned long n) {
    volatile unsigned char *d = dst;
    for (unsigned long i = 0; i < n; i++) d[i] = (unsigned char)c;
    return dst;
}
__attribute__((used)) void *memcpy(void *dst, const void *src, unsigned long n) {
    volatile unsigned char *d = dst;
    const volatile unsigned char *s = src;
    for (unsigned long i = 0; i < n; i++) d[i] = s[i];
    return dst;
}

static inline unsigned long m4_len(const char *s) {
    unsigned long n = 0;
    while (s[n]) n++;
    return n;
}
static inline void say(const char *s) { tweak_write(s, m4_len(s)); }

static inline void say_num(const char *label, long v) {
    char buf[48];
    unsigned long n = 0;
    while (label[n] && n < 24) { buf[n] = label[n]; n++; }
    unsigned long u = v < 0 ? (unsigned long)-v : (unsigned long)v;
    char tmp[20];
    int k = 0;
    do { tmp[k++] = (char)('0' + u % 10); u /= 10; } while (u && k < 20);
    if (v < 0) buf[n++] = '-';
    while (k) buf[n++] = tmp[--k];
    buf[n++] = '\n';
    tweak_write(buf, n);
}

static inline __attribute__((noreturn)) void m4_fail(int line) {
    say_num("m4: FAIL line ", line);
    for (;;) tweak_exit(line);
}

/* Thread stacks: a committed private reservation; the top slot holds the
 * return address so a returning entry function exits the thread. */
static inline unsigned long m4_stack(unsigned long size, unsigned long *base_out) {
    long base = tweak_vm_reserve(0, size, RW, TWEAK_VM_COMMIT);
    CHECK(base > 0);
    unsigned long top = (unsigned long)base + size;
    *(unsigned long *)(top - 8) = (unsigned long)tweak_thread_return;
    if (base_out) *base_out = (unsigned long)base;
    return top - 8;
}

static inline long m4_thread(long (*fn)(long), long arg, unsigned long fs, unsigned long gs, unsigned long *stack) {
    return tweak_thread_create((void *)fn, m4_stack(16384, stack), (unsigned long)arg, 0, fs, gs);
}

/* Joins a thread handle, checks its exit record, closes it, frees its stack. */
static inline long m4_join(long h, unsigned long stack) {
    TweakExitInfo info;
    CHECK(tweak_wait_one(h, TWEAK_WAIT_INFINITE) == 0);
    CHECK(tweak_exit_info(h, &info, sizeof(info)) == 0 && info.size == sizeof(info));
    CHECK(tweak_close(h) == 0);
    if (stack) CHECK(tweak_vm_release(stack) == 0);
    return info.status;
}

/* Finds a handle of the given type and rights injected by a parent. A fresh
 * process has only generation-1 ids; poll briefly because the parent may
 * inject after this process has started running. */
static inline long m4_find(long type, unsigned long rights) {
    for (int tries = 0; tries < 400; tries++) {
        for (long slot = 1; slot <= 16; slot++) {
            long id = (1L << 8) | slot;
            long info = tweak_handle_info(id);
            if (info > 0 && (info >> 32) == type && (unsigned long)(info & 0xFFFFFFFF) == rights) return id;
        }
        tweak_sleep(1);
    }
    m4_fail(__LINE__);
}

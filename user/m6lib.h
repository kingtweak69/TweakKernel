#pragma once
#include "m4lib.h"

/* M6 native ABI (syscalls 71-80): framebuffer, keyboard, terminal channels,
 * spawning with handles. Mirrors include/tweak/syscall.h. */

#undef CHECK
#define CHECK(c) do { if (!(c)) m6_fail(__LINE__); } while (0)

#define TWEAK_HANDLE_FB 12
#define TWEAK_HANDLE_INPUT 13
#define TWEAK_HANDLE_TERM 14
#define TWEAK_VM_TYPE_DEVICE 4

typedef struct {
    unsigned long va, size;
    unsigned int width, height, stride, format;
} TweakFbInfo;

#define TWEAK_TERM_INTERRUPT 1u
#define TWEAK_TERM_SUSPEND 2u
#define TWEAK_TERM_EOF 3u
#define TWEAK_TERM_RESIZE 4u
#define TWEAK_TERM_SET_MODE 16u
#define TWEAK_TERM_TAKE_EVENTS 17u
#define TWEAK_TERM_MODE_HIDDEN_INPUT 1u
#define TWEAK_TERM_EV_INTERRUPT 1u
#define TWEAK_TERM_EV_SUSPEND 2u
#define TWEAK_TERM_EV_RESIZE 4u

typedef struct {
    unsigned short cols, rows;
    unsigned int mode, events, in_used, out_used, peer_open, side, reserved;
} TweakTermInfo;

long tweak_fb_acquire(TweakFbInfo *out);
long tweak_input_open(void);
long tweak_input_read(long h, void *buf, unsigned long len);
long tweak_term_create(long out[2]);
long tweak_term_read(long h, void *buf, unsigned long len);
long tweak_term_write(long h, const void *buf, unsigned long len);
long tweak_term_control(long h, unsigned long op, unsigned long arg);
long tweak_term_query(long h, TweakTermInfo *out);
long tweak_spawn_ex(const char *name, unsigned long len, const long *handles, unsigned long count);
long tweak_inherit_ex(unsigned long index);

static inline __attribute__((noreturn)) void m6_fail(int line) {
    say_num("m6: FAIL line ", line);
    for (;;) tweak_exit(line);
}

static inline int m6_eq(const char *a, const char *b, unsigned long n) {
    for (unsigned long i = 0; i < n; i++) {
        if (a[i] != b[i]) return 0;
    }
    return 1;
}

/* Writes all of buf, waiting on the handle whenever the ring is full. */
static inline long term_write_all(long h, const char *buf, unsigned long len) {
    unsigned long done = 0;
    while (done < len) {
        long n = tweak_term_write(h, buf + done, len - done);
        if (n == -TWEAK_ERR_AGAIN) {
            tweak_wait_one(h, TWEAK_WAIT_INFINITE);
            continue;
        }
        if (n < 0) return n;
        done += (unsigned long)n;
    }
    return (long)done;
}

static inline long term_say(long h, const char *s) { return term_write_all(h, s, m4_len(s)); }

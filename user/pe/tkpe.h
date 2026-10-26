#pragma once

/* Freestanding helpers for the M7 Windows test images. These are real
 * PE32+ programs built with clang for x86_64-pc-windows-msvc and linked by
 * lld-link; they use the Microsoft x64 ABI internally and talk to the
 * kernel with raw Tweak syscalls (the job TweakWin's ntdll does for real
 * programs). */

typedef unsigned long long u64;
typedef long long i64;
typedef unsigned int u32;
typedef unsigned short u16;
typedef unsigned char u8;

#define SYS_DEBUG 0
#define SYS_EXIT 2
#define SYS_VM_PROTECT 40

static inline i64 tk_sys3(u64 n, u64 a0, u64 a1, u64 a2) {
    i64 ret;
    __asm__ volatile("syscall" : "=a"(ret) : "a"(n), "D"(a0), "S"(a1), "d"(a2) : "rcx", "r11", "memory");
    return ret;
}

static inline u64 tk_strlen(const char *s) {
    u64 n = 0;
    while (s[n]) n++;
    return n;
}

static inline void tk_say(const char *s) {
    tk_sys3(SYS_DEBUG, (u64)s, tk_strlen(s), 0);
}

static inline __declspec(noreturn) void tk_exit(i64 code) {
    tk_sys3(SYS_EXIT, (u64)code, 0, 0);
    for (;;) {
    }
}

/* The linker-provided symbol at the image's base (its DOS header). */
extern const u8 __ImageBase[];

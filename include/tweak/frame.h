#pragma once

#include "tweak/types.h"

/* Lowest address first. Matches the pushes in scripts/gen_isr.py and syscall_entry. */
typedef struct InterruptFrame {
    u64 r15, r14, r13, r12, r11, r10, r9, r8;
    u64 rdi, rsi, rbp, rbx, rdx, rcx, rax;
    u64 vector;
    u64 err;
    u64 rip, cs, rflags, rsp, ss;
} InterruptFrame;

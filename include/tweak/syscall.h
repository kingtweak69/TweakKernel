#pragma once

#include "tweak/types.h"

/* Tweak-native syscall ABI. Not Linux, not POSIX.
 *
 * Entry is the SYSCALL instruction:
 *   rax = number
 *   rdi, rsi, rdx = arguments
 *   rcx and r11 are clobbered by the CPU (return RIP and RFLAGS)
 * Return:
 *   rax = 0 or a positive handle/value, or a negative TWEAK_ERR_*
 *   the same-process fast path returns with SYSRET
 *   a switch returns with IRETQ from this same frame layout
 *
 * Numbers are stable for M1 only.
 */
#define TWEAK_SYS_DEBUG 0u
#define TWEAK_SYS_YIELD 1u
#define TWEAK_SYS_EXIT 2u
#define TWEAK_SYS_MAP 3u
#define TWEAK_SYS_HANDLE 4u
#define TWEAK_SYS_TICKS 5u
#define TWEAK_SYS_COUNT 6u

#define TWEAK_ERR_NOSYS 1
#define TWEAK_ERR_FAULT 2
#define TWEAK_ERR_INVAL 3
#define TWEAK_ERR_NOMEM 4
#define TWEAK_ERR_BADH 5

int tweak_syscall_supported(u64 id);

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
 * Numbers 0 through 5 are the frozen M1 set. M2 adds the calls below them.
 * TWEAK_SYS_ABI returns TWEAK_ABI_VERSION. A negative rax is always one of
 * the TWEAK_ERR_* values. 0 and positive results are successes.
 */
#define TWEAK_SYS_DEBUG 0u
#define TWEAK_SYS_YIELD 1u
#define TWEAK_SYS_EXIT 2u
#define TWEAK_SYS_MAP 3u
#define TWEAK_SYS_HANDLE 4u
#define TWEAK_SYS_TICKS 5u
#define TWEAK_SYS_SLEEP 6u
#define TWEAK_SYS_SPAWN 7u
#define TWEAK_SYS_WAIT 8u
#define TWEAK_SYS_ANON 9u
#define TWEAK_SYS_UNMAP 10u
#define TWEAK_SYS_PORT 11u
#define TWEAK_SYS_SEND 12u
#define TWEAK_SYS_RECV 13u
#define TWEAK_SYS_ABI 14u
#define TWEAK_SYS_INHERIT 15u
#define TWEAK_SYS_CLOSE 16u
#define TWEAK_SYS_PROTECT 17u
#define TWEAK_SYS_DUP_PORT 18u
#define TWEAK_SYS_COUNT 19u

#define TWEAK_ABI_VERSION 2u

#define TWEAK_PROT_READ 1u
#define TWEAK_PROT_WRITE 2u
#define TWEAK_PROT_EXEC 4u

#define TWEAK_ERR_NOSYS 1
#define TWEAK_ERR_FAULT 2
#define TWEAK_ERR_INVAL 3
#define TWEAK_ERR_NOMEM 4
#define TWEAK_ERR_BADH 5
#define TWEAK_ERR_PERM 6
#define TWEAK_ERR_AGAIN 7

int tweak_syscall_supported(u64 id);

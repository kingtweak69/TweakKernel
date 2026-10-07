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
/* M4 (append-only). Arguments 3..5 are r10, r8, r9 (rcx is clobbered by SYSCALL). */
#define TWEAK_SYS_THREAD_CREATE 19u
#define TWEAK_SYS_THREAD_EXIT 20u
#define TWEAK_SYS_THREAD_SELF 21u
#define TWEAK_SYS_TLS_SET 22u
#define TWEAK_SYS_TLS_GET 23u
#define TWEAK_SYS_WAIT_ONE 24u
#define TWEAK_SYS_WAIT_ANY 25u
#define TWEAK_SYS_EVENT_CREATE 26u
#define TWEAK_SYS_EVENT_SET 27u
#define TWEAK_SYS_EVENT_RESET 28u
#define TWEAK_SYS_SEM_CREATE 29u
#define TWEAK_SYS_SEM_RELEASE 30u
#define TWEAK_SYS_HANDLE_DUP 31u
#define TWEAK_SYS_HANDLE_INFO 32u
#define TWEAK_SYS_EXIT_INFO 33u
#define TWEAK_SYS_PROCESS_SELF 34u
#define TWEAK_SYS_PROCESS_TERMINATE 35u
#define TWEAK_SYS_VM_RESERVE 36u
#define TWEAK_SYS_VM_COMMIT 37u
#define TWEAK_SYS_VM_DECOMMIT 38u
#define TWEAK_SYS_VM_RELEASE 39u
#define TWEAK_SYS_VM_PROTECT 40u
#define TWEAK_SYS_VM_QUERY 41u
#define TWEAK_SYS_SECTION_CREATE 42u
#define TWEAK_SYS_SECTION_MAP 43u
#define TWEAK_SYS_SECTION_UNMAP 44u
#define TWEAK_SYS_EXC_HANDLER 45u
#define TWEAK_SYS_EXC_RETURN 46u
#define TWEAK_SYS_ABI_INFO 47u
/* M5 (append-only). */
#define TWEAK_SYS_HANDLE_LIMIT 48u
#define TWEAK_SYS_WAIT_MULTIPLE 49u
#define TWEAK_SYS_MUTEX_CREATE 50u
#define TWEAK_SYS_MUTEX_RELEASE 51u
#define TWEAK_SYS_COUNT 52u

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
/* M4: the object or range exists but its state forbids the operation
 * (still running, range in use, W^X alias conflict, not in an exception). */
#define TWEAK_ERR_STATE 8

/* ABI_INFO selectors. ABI_INFO(0) equals TWEAK_SYS_ABI, which stays 2. */
#define TWEAK_ABI_INFO_VERSION 0u
#define TWEAK_ABI_INFO_SYSCALLS 1u
#define TWEAK_ABI_INFO_FEATURES 2u
#define TWEAK_FEATURE_THREADS (1u << 0)
#define TWEAK_FEATURE_FPU (1u << 1)
#define TWEAK_FEATURE_TLS (1u << 2)
#define TWEAK_FEATURE_WAIT (1u << 3)
#define TWEAK_FEATURE_EVENT (1u << 4)
#define TWEAK_FEATURE_SEMAPHORE (1u << 5)
#define TWEAK_FEATURE_DUP (1u << 6)
#define TWEAK_FEATURE_VM (1u << 7)
#define TWEAK_FEATURE_SECTION (1u << 8)
#define TWEAK_FEATURE_EXCEPTION (1u << 9)
#define TWEAK_FEATURE_HANDLE_GROWTH (1u << 10)
#define TWEAK_FEATURE_WAIT_ALL (1u << 11)
#define TWEAK_FEATURE_MUTEX (1u << 12)

/* Waits. Success is the zero-based index of the satisfying handle. */
#define TWEAK_WAIT_TIMEOUT 0x102
/* M5: added to the result when the acquisition was an abandoned mutex. */
#define TWEAK_WAIT_ABANDONED 0x80
#define TWEAK_WAIT_INFINITE (~0ULL)
#define TWEAK_WAIT_MAX 8u

/* WAIT_MULTIPLE flags. */
#define TWEAK_WAIT_ALL 1u
#define TWEAK_MUTEX_OWNED 1u

#define TWEAK_EVENT_MANUAL 1u
#define TWEAK_EVENT_SIGNALED 2u
#define TWEAK_SEM_MAX 0x7FFFFFFFu

#define TWEAK_TLS_FS 0u
#define TWEAK_TLS_GS 1u

/* Exit information (EXIT_INFO), fixed-width version 1. */
#define TWEAK_EXIT_NORMAL 1u
#define TWEAK_EXIT_FAULT 2u
#define TWEAK_EXIT_KILLED 3u
typedef struct {
    u32 size;
    u32 reason;
    i64 status;
    u64 detail;
    u64 id;
} TweakExitInfo;
_Static_assert(sizeof(TweakExitInfo) == 32, "TweakExitInfo v1 is 32 bytes");

/* VM. Protection 0 means committed but inaccessible (VM_* calls only). */
#define TWEAK_PROT_NONE 0u
#define TWEAK_VM_COMMIT 1u
#define TWEAK_VM_STATE_FREE 1u
#define TWEAK_VM_STATE_RESERVED 2u
#define TWEAK_VM_STATE_COMMITTED 3u
#define TWEAK_VM_TYPE_NONE 0u
#define TWEAK_VM_TYPE_FIXED 1u
#define TWEAK_VM_TYPE_PRIVATE 2u
#define TWEAK_VM_TYPE_SECTION 3u
typedef struct {
    u64 base;
    u64 size;
    u64 region_base;
    u64 region_size;
    u32 state;
    u32 prot;
    u32 type;
    u32 reserved;
} TweakVmInfo;
_Static_assert(sizeof(TweakVmInfo) == 48, "TweakVmInfo v1 is 48 bytes");

/* User exception record, version 1, written to the faulting thread's stack. */
#define TWEAK_EXC_VERSION 1u
#define TWEAK_EXC_CONTINUE 0u
#define TWEAK_EXC_TERMINATE 1u
typedef struct {
    u32 size;
    u32 version;
    u64 vector;
    u64 error_code;
    u64 fault_address;
    u64 rip, rsp, rflags;
    u64 rax, rbx, rcx, rdx, rsi, rdi, rbp;
    u64 r8, r9, r10, r11, r12, r13, r14, r15;
    u64 reserved[2];
} TweakExceptionRecord;
_Static_assert(sizeof(TweakExceptionRecord) == 192, "TweakExceptionRecord v1 is 192 bytes");

int tweak_syscall_supported(u64 id);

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
#define TWEAK_SYS_THREAD_SUSPEND 52u
#define TWEAK_SYS_THREAD_RESUME 53u
#define TWEAK_SYS_THREAD_TERMINATE 54u
#define TWEAK_SYS_THREAD_GET_CONTEXT 55u
#define TWEAK_SYS_THREAD_SET_CONTEXT 56u
#define TWEAK_SYS_APC_DISPATCHER 57u
#define TWEAK_SYS_APC_QUEUE 58u
#define TWEAK_SYS_APC_RETURN 59u
#define TWEAK_SYS_NS_CREATE 60u
#define TWEAK_SYS_NS_OPEN 61u
#define TWEAK_SYS_FILE_CREATE 62u
#define TWEAK_SYS_FILE_READ 63u
#define TWEAK_SYS_FILE_WRITE 64u
#define TWEAK_SYS_FILE_QUERY 65u
#define TWEAK_SYS_COMPLETION_CREATE 66u
#define TWEAK_SYS_COMPLETION_POST 67u
#define TWEAK_SYS_COMPLETION_GET 68u
#define TWEAK_SYS_IO_SUBMIT 69u
#define TWEAK_SYS_IO_CANCEL 70u
/* M6: devices, terminal channels, spawning with handles. */
#define TWEAK_SYS_FB_ACQUIRE 71u
#define TWEAK_SYS_INPUT_OPEN 72u
#define TWEAK_SYS_INPUT_READ 73u
#define TWEAK_SYS_TERM_CREATE 74u
#define TWEAK_SYS_TERM_READ 75u
#define TWEAK_SYS_TERM_WRITE 76u
#define TWEAK_SYS_TERM_CONTROL 77u
#define TWEAK_SYS_TERM_QUERY 78u
#define TWEAK_SYS_SPAWN_EX 79u
#define TWEAK_SYS_INHERIT_EX 80u
/* M7: device handles (docs/DRIVERS.md). A driver claims one PCI function,
 * maps its register windows, binds its MSI/MSI-X vectors to events and
 * allocates DMA memory that only that device can reach (IOMMU). */
#define TWEAK_SYS_DEVICE_LIST 81u
#define TWEAK_SYS_DEVICE_CLAIM 82u
#define TWEAK_SYS_DEVICE_CONFIG 83u
#define TWEAK_SYS_DEVICE_MAP_REGION 84u
#define TWEAK_SYS_DEVICE_IRQ 85u
#define TWEAK_SYS_DMA_ALLOC 86u
#define TWEAK_SYS_DMA_FREE 87u
#define TWEAK_SYS_DEVICE_RESET 88u
#define TWEAK_SYS_COUNT 89u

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
#define TWEAK_FEATURE_SUSPEND (1u << 13)
#define TWEAK_FEATURE_CONTEXT (1u << 14)
#define TWEAK_FEATURE_APC (1u << 15)
#define TWEAK_FEATURE_NAMESPACE (1u << 16)
#define TWEAK_FEATURE_IMAGE_SECTION (1u << 17)
#define TWEAK_FEATURE_FILE (1u << 18)
#define TWEAK_FEATURE_COMPLETION (1u << 19)
#define TWEAK_FEATURE_FB (1u << 20)
#define TWEAK_FEATURE_INPUT (1u << 21)
#define TWEAK_FEATURE_TERM (1u << 22)
#define TWEAK_FEATURE_SPAWN_EX (1u << 23)

/* Waits. Success is the zero-based index of the satisfying handle. */
#define TWEAK_WAIT_TIMEOUT 0x102
/* M5: added to the result when the acquisition was an abandoned mutex. */
#define TWEAK_WAIT_ABANDONED 0x80
#define TWEAK_WAIT_INFINITE (~0ULL)
#define TWEAK_WAIT_MAX 8u

/* WAIT_MULTIPLE flags. ALERTABLE also allows count 0 (an alertable sleep). */
#define TWEAK_WAIT_ALL 1u
#define TWEAK_WAIT_ALERTABLE 2u
/* An alertable wait ended because a user APC is being delivered. */
#define TWEAK_WAIT_IO_COMPLETION 0xC0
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
#define TWEAK_VM_TYPE_DEVICE 4u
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

/* THREAD_CREATE flags (M5). */
#define TWEAK_THREAD_SUSPENDED 1u
#define TWEAK_SUSPEND_MAX 127u

/* Thread context, version 1 (GET/SET_CONTEXT). flags selects the groups a
 * SET applies; GET fills every group and reports them in flags. */
#define TWEAK_CONTEXT_VERSION 1u
#define TWEAK_CONTEXT_CONTROL 1u  /* rip, rsp, rflags */
#define TWEAK_CONTEXT_INTEGER 2u  /* rax..r15 */
#define TWEAK_CONTEXT_SEGMENTS 4u /* fs_base, gs_base */
#define TWEAK_CONTEXT_FLOATING 8u /* fxsave (x87, MXCSR, XMM0-15) */
#define TWEAK_CONTEXT_XSTATE 16u  /* ymm_hi (AVX upper halves), when enabled */
#define TWEAK_CONTEXT_ALL 31u
#define TWEAK_XSTATE_X87 1u
#define TWEAK_XSTATE_SSE 2u
#define TWEAK_XSTATE_AVX 4u
typedef struct {
    u32 size;
    u32 version;
    u32 flags;
    u32 reserved0;
    u64 rip, rsp, rflags;
    u64 rax, rbx, rcx, rdx, rsi, rdi, rbp;
    u64 r8, r9, r10, r11, r12, r13, r14, r15;
    u64 fs_base, gs_base;
    u64 xstate_mask; /* GET: TWEAK_XSTATE_* components present */
    u64 reserved1[3];
    u8 fxsave[512];  /* FXSAVE64 layout */
    u8 ymm_hi[256];  /* YMM0..15 bits 255:128 */
    u8 reserved2[48];
} TweakThreadContext;
_Static_assert(sizeof(TweakThreadContext) == 1024, "TweakThreadContext v1 is 1024 bytes");
_Static_assert(__builtin_offsetof(TweakThreadContext, fxsave) == 208, "fxsave offset");

/* User APC delivery record, version 1, written to the target's stack. */
#define TWEAK_APC_VERSION 1u
/* EXIT_INFO detail when a process dies because an APC frame could not be
 * written to its thread's stack (reason FAULT). */
#define TWEAK_APC_FAULT_DETAIL 0x100u
typedef struct {
    u32 size;
    u32 version;
    u64 routine;
    u64 args[3];
    u64 rip, rsp, rflags; /* context the APC interrupted */
    u64 rax, rbx, rcx, rdx, rsi, rdi, rbp;
    u64 r8, r9, r10, r11, r12, r13, r14, r15;
    u64 reserved[3];
} TweakApcRecord;
_Static_assert(sizeof(TweakApcRecord) == 208, "TweakApcRecord v1 is 208 bytes");

/* SECTION_CREATE flags. IMAGE enforces W^X per page (for PE images with
 * disjoint RX .text and RW .data in one section) instead of per object. */
#define TWEAK_SECTION_IMAGE 1u

/* NS_CREATE/NS_OPEN object classes (match the KOBJ_* kinds that are namable). */
#define TWEAK_NS_EVENT 4u
#define TWEAK_NS_SEMAPHORE 5u
#define TWEAK_NS_SECTION 6u
#define TWEAK_NS_MUTEX 7u
/* NS_CREATE flag: open the existing object if the name is already taken
 * (same class), instead of failing with STATE. */
#define TWEAK_NS_OPEN_IF_EXISTS 1u
#define TWEAK_NAME_MAX 64u

/* File handle classes for IO_SUBMIT.op. */
#define TWEAK_IO_READ 1u
#define TWEAK_IO_WRITE 2u

typedef struct {            /* FILE_QUERY, 16 bytes */
    u64 size;
    u64 capacity;
} TweakFileInfo;
_Static_assert(sizeof(TweakFileInfo) == 16, "TweakFileInfo v1 is 16 bytes");

typedef struct {            /* COMPLETION_GET / POST record, 32 bytes */
    u64 key;
    i64 status;             /* >= 0 bytes, or negative TWEAK_ERR_* */
    u64 info;               /* request id for an I/O completion */
    u64 reserved;
} TweakIoCompletion;
_Static_assert(sizeof(TweakIoCompletion) == 32, "TweakIoCompletion v1 is 32 bytes");

typedef struct {            /* IO_SUBMIT request, 64 bytes, version 1 */
    u32 size;
    u32 version;
    u32 op;                 /* TWEAK_IO_READ or TWEAK_IO_WRITE */
    u32 flags;
    i64 file;
    i64 completion;
    u64 buffer;
    u64 length;
    u64 offset;
    u64 key;
} TweakIoRequest;
_Static_assert(sizeof(TweakIoRequest) == 64, "TweakIoRequest v1 is 64 bytes");
#define TWEAK_IO_REQUEST_VERSION 1u

/* ---- M6 ---- */

/* FB_ACQUIRE result, 32 bytes. format is the UEFI GOP pixel format, 4 bytes
 * per pixel: 0 = bytes R,G,B,x (a u32 pixel is 0x00BBGGRR), 1 = bytes B,G,R,x
 * (a u32 pixel is 0x00RRGGBB). */
typedef struct {
    u64 va;     /* first pixel in the caller's address space */
    u64 size;   /* mapped bytes from va */
    u32 width;
    u32 height;
    u32 stride; /* pixels per scanline */
    u32 format;
} TweakFbInfo;
_Static_assert(sizeof(TweakFbInfo) == 32, "TweakFbInfo v1 is 32 bytes");

/* TERM_CREATE writes {host, client}. */
#define TWEAK_TERM_HOST 0u
#define TWEAK_TERM_CLIENT 1u
/* TERM_CONTROL ops. Host end: */
#define TWEAK_TERM_INTERRUPT 1u /* flushes IN, raises EV_INTERRUPT */
#define TWEAK_TERM_SUSPEND 2u   /* raises EV_SUSPEND */
#define TWEAK_TERM_EOF 3u       /* the client's next read of an empty IN returns 0 */
#define TWEAK_TERM_RESIZE 4u    /* arg = cols | rows << 16; raises EV_RESIZE */
/* Client end: */
#define TWEAK_TERM_SET_MODE 16u    /* arg = TWEAK_TERM_MODE_* */
#define TWEAK_TERM_TAKE_EVENTS 17u /* returns and clears pending events */
#define TWEAK_TERM_MODE_HIDDEN_INPUT 1u /* input is not echoed (a password prompt) */
#define TWEAK_TERM_MODE_MASK 1u
#define TWEAK_TERM_EV_INTERRUPT 1u
#define TWEAK_TERM_EV_SUSPEND 2u
#define TWEAK_TERM_EV_RESIZE 4u

typedef struct { /* TERM_QUERY, 32 bytes */
    u16 cols;
    u16 rows;
    u32 mode;
    u32 events;
    u32 in_used;  /* bytes queued host -> client */
    u32 out_used; /* bytes queued client -> host */
    u32 peer_open;
    u32 side; /* TWEAK_TERM_HOST or TWEAK_TERM_CLIENT */
    u32 reserved;
} TweakTermInfo;
_Static_assert(sizeof(TweakTermInfo) == 32, "TweakTermInfo v1 is 32 bytes");

/* SPAWN_EX passes up to this many handles; the child reads them with
 * INHERIT_EX(index). */
#define TWEAK_SPAWN_HANDLES 4u

int tweak_syscall_supported(u64 id);

/* ---- M7 device ABI ---- */

/* TweakDeviceBar.flags */
#define TWEAK_BAR_MEM32 1u
#define TWEAK_BAR_MEM64 2u
#define TWEAK_BAR_IO 3u
#define TWEAK_BAR_KIND_MASK 0xFu
#define TWEAK_BAR_PREFETCH 0x10u

typedef struct {
    u64 size;
    u32 index;
    u32 flags;
} TweakDeviceBar;

typedef struct {
    u32 address; /* segment << 16 | bus << 8 | device << 3 | function */
    u16 vendor;
    u16 device;
    u8 class_code;
    u8 subclass;
    u8 prog_if;
    u8 revision;
    u16 msix_count;
    u8 msi;
    u8 claimed;
    u32 bar_count;
    u32 config_size;
    TweakDeviceBar bar[6];
} TweakDeviceInfo;

/* DEVICE_CONFIG(handle, offset, width | TWEAK_CONFIG_WRITE, value): width
 * 1, 2 or 4, naturally aligned. Reads return the value. Writes are refused
 * for the BARs, expansion ROM, interrupt line/pin and the MSI/MSI-X
 * capabilities (the kernel owns those); the command register keeps only
 * I/O, memory, bus master, SERR, parity and INTx-disable bits. */
#define TWEAK_CONFIG_WRITE 0x100u

/* DEVICE_MAP_REGION(handle, bar index, flags, TweakRegionInfo *): uncached
 * unless TWEAK_MAP_WC (prefetchable BARs only). Pages holding the MSI-X
 * table or PBA are left unmapped. */
#define TWEAK_MAP_WC 1u
typedef struct {
    u64 va;
    u64 size;
} TweakRegionInfo;

/* DMA_ALLOC(handle, bytes, flags, TweakDmaInfo *): zeroed, pinned memory
 * mapped read/write in the caller and at iova in the device's IOMMU domain
 * (read-only for the device with TWEAK_DMA_DEVICE_READONLY). At most 4 MiB
 * per buffer. DMA_FREE(handle, iova) revokes the device's access; the
 * caller's view stays until it unmaps it (SECTION_UNMAP). */
#define TWEAK_DMA_DEVICE_READONLY 1u
typedef struct {
    u64 va;
    u64 iova;
    u64 size;
} TweakDmaInfo;

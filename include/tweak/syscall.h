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
/* PROCESS_TERMINATE a2: also end every live process the target created,
 * directly or through live descendants. */
#define TWEAK_TERMINATE_TREE 1u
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
/* M7: storage, filesystems and Windows (PE32+) images (still ABI 2). */
#define TWEAK_SYS_VOLUME_INFO 71u
#define TWEAK_SYS_FS_OPEN 72u
#define TWEAK_SYS_FS_READDIR 73u
#define TWEAK_SYS_IMAGE_CREATE 74u
#define TWEAK_SYS_IMAGE_QUERY 75u
#define TWEAK_SYS_IMAGE_MAP 76u
#define TWEAK_SYS_IMAGE_UNMAP 77u
#define TWEAK_SYS_PROCESS_CREATE_IMAGE 78u
/* M8: native TweakOS processes, pipes, keyboard, display (still ABI 2). */
#define TWEAK_SYS_PROCESS_SPAWN 79u
#define TWEAK_SYS_PIPE_CREATE 80u
#define TWEAK_SYS_PIPE_READ 81u
#define TWEAK_SYS_PIPE_WRITE 82u
#define TWEAK_SYS_INPUT_OPEN 83u
#define TWEAK_SYS_INPUT_READ 84u
#define TWEAK_SYS_DISPLAY_INFO 85u
#define TWEAK_SYS_DISPLAY_MAP 86u
/* M9: TweakFS writes (still ABI 2). */
#define TWEAK_SYS_FS_MKDIR 87u
#define TWEAK_SYS_FS_REMOVE 88u
#define TWEAK_SYS_FS_RENAME 89u
#define TWEAK_SYS_FILE_SET_SIZE 90u
#define TWEAK_SYS_FS_STAT 91u
/* M10: TweakFS snapshots (still ABI 2). */
#define TWEAK_SYS_FS_SNAPSHOT_CREATE 92u
#define TWEAK_SYS_FS_SNAPSHOT_LIST 93u
#define TWEAK_SYS_FS_SNAPSHOT_DELETE 94u
#define TWEAK_SYS_FS_SNAPSHOT_ROLLBACK 95u
/* M11: boot trials (still ABI 2). */
#define TWEAK_SYS_FS_BOOT_CONFIRM 96u
#define TWEAK_SYS_CLOCK_WALL 97u /* M15: wall-clock nanoseconds since the Unix epoch */
#define TWEAK_SYS_INPUT_INFO 98u /* 0.16.5: what the input drivers have seen (TweakInputInfo) */
#define TWEAK_SYS_KLOG_READ 99u  /* 0.17.0: buffer, capacity -> the newest kernel log bytes */
/* 0.18.0: PCI devices a driver program can own (tweak/pcidev.h). */
#define TWEAK_SYS_PCI_INFO 100u    /* index, TweakPciDevice*, size (>= 128) -> 0 */
#define TWEAK_SYS_PCI_CLAIM 101u   /* index -> 0 */
#define TWEAK_SYS_PCI_COMMAND 102u /* index, memory/master bits -> the command register */
#define TWEAK_SYS_PCI_MAP_BAR 103u /* index, bar, offset, size -> user address (uncached) */
#define TWEAK_SYS_DMA_ALLOC 104u   /* 0.18.1: size, flags (1 contiguous) -> user address */
#define TWEAK_SYS_DMA_PHYS 105u    /* address, u64* out, max pages -> pages in the region */
#define TWEAK_SYS_PCI_CONFIG_READ 106u /* 0.20.0: index, offset (dword-aligned, < 256) -> the dword */
#define TWEAK_SYS_CLOCK_ADJUST 107u  /* 0.20.0: signed seconds -> the new wall clock in seconds */
#define TWEAK_SYS_KERNEL_UPDATE 108u /* 0.20.2: buffer, length (an x86-64 ELF kernel) -> 0; boots after REBOOT */
#define TWEAK_SYS_REBOOT 109u        /* 0.20.2: flushes the disks and restarts the machine; does not return */
#define TWEAK_SYS_MEM_INFO 110u      /* 0.20.3: u64 out[3] (usable, free, kernel heap pages) -> 0 */
#define TWEAK_SYS_HANDLE_DUP_FROM 111u /* 0.21.2: (process, id, rights; 0 = same) -> a copy of that process's handle here */
#define TWEAK_SYS_THREAD_URGENT 112u /* 0.22.0: (thread or 0 = this one, 0/1) -> what it was; an urgent thread runs first when it wakes (sound) */
#define TWEAK_SYS_CLOCK_NS 113u      /* 0.22.1: () -> nanoseconds since boot, fine steps; TICKS is this / 10 ms */
#define TWEAK_SYS_NS_PUBLISH 114u    /* 0.22.1: (handle, name, len) -> 0: names an unnamed event, semaphore, mutex or section */
#define TWEAK_SYS_COUNT 115u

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
/* M7: the named path, volume or directory entry does not exist. */
#define TWEAK_ERR_NOENT 9
/* M7: well-formed input the kernel deliberately does not support
 * (a 32-bit PE32 image, a PE for another machine). */
#define TWEAK_ERR_NOTSUP 10
/* M7: a device read failed, or a volume's metadata contradicts itself. */
#define TWEAK_ERR_IO 11
/* M9: the name already exists; the volume is full; a directory to remove
 * is not empty. */
#define TWEAK_ERR_EXIST 12
#define TWEAK_ERR_NOSPC 13
#define TWEAK_ERR_NOTEMPTY 14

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
#define TWEAK_FEATURE_STORAGE (1u << 20)  /* M7: volumes, FS_OPEN, FS_READDIR */
#define TWEAK_FEATURE_PE_IMAGE (1u << 21) /* M7: IMAGE_*, PROCESS_CREATE_IMAGE */
#define TWEAK_FEATURE_SPAWN (1u << 22)    /* M8: PROCESS_SPAWN of native ELF files */
#define TWEAK_FEATURE_PIPE (1u << 23)     /* M8: PIPE_* */
#define TWEAK_FEATURE_INPUT (1u << 24)    /* M8: INPUT_* (keyboard) */
#define TWEAK_FEATURE_DISPLAY (1u << 25)  /* M8: DISPLAY_* (framebuffer) */
#define TWEAK_FEATURE_FS_WRITE (1u << 26) /* M9: writable volumes (TweakFS) */
#define TWEAK_FEATURE_FS_SNAPSHOT (1u << 27) /* M10: FS_SNAPSHOT_* */
#define TWEAK_FEATURE_BOOT_TRIAL (1u << 28)  /* M11: ROLLBACK_TRIAL, FS_BOOT_CONFIRM */
#define TWEAK_FEATURE_POINTER (1u << 29)     /* M12: INPUT_OPEN(TWEAK_INPUT_POINTER) */
#define TWEAK_FEATURE_WALL_CLOCK (1u << 30)  /* M15: CLOCK_WALL */
#define TWEAK_FEATURE_INPUT_INFO (1u << 31)  /* INPUT_INFO */

/* Waits. Success is the zero-based index of the satisfying handle. */
#define TWEAK_WAIT_TIMEOUT 0x102
/* M5: added to the result when the acquisition was an abandoned mutex. */
#define TWEAK_WAIT_ABANDONED 0x80
#define TWEAK_WAIT_INFINITE (~0ULL)
#define TWEAK_WAIT_MAX 64u /* as many as Win32's MAXIMUM_WAIT_OBJECTS; was 8 */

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
#define TWEAK_VM_TYPE_IMAGE 4u /* M7: private copy of a PE image (IMAGE_MAP) */
#define TWEAK_VM_TYPE_DEVICE 5u /* M8: device memory (DISPLAY_MAP) */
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

/* ---- M7 ---- */

#define TWEAK_FS_FAT12 12u
#define TWEAK_FS_FAT16 16u
#define TWEAK_FS_FAT32 32u
#define TWEAK_FS_TWEAKFS 0x7F5u /* M9 */
typedef struct {            /* VOLUME_INFO, 64 bytes, version 1; with a size of 72
                             * or more, a u64 of free bytes follows */
    u32 size;
    u32 version;
    u32 fs_type;            /* TWEAK_FS_* */
    u32 flags;              /* TWEAK_VOLUME_* */
    u64 sectors;            /* 512-byte sectors in the volume */
    u64 cluster_bytes;
    u32 device;             /* block device index */
    u32 partition;          /* 1-based table index, 0 = whole disk */
    char label[24];         /* NUL-terminated volume label */
} TweakVolumeInfo;
_Static_assert(sizeof(TweakVolumeInfo) == 64, "TweakVolumeInfo v1 is 64 bytes");
#define TWEAK_VOLUME_VERSION 1u
#define TWEAK_VOLUME_READONLY 1u

#define TWEAK_FS_PATH_MAX 260u
#define TWEAK_FS_NAME_MAX 255u
#define TWEAK_FATTR_READONLY 0x01u
#define TWEAK_FATTR_HIDDEN 0x02u
#define TWEAK_FATTR_SYSTEM 0x04u
#define TWEAK_FATTR_DIRECTORY 0x10u
#define TWEAK_FATTR_ARCHIVE 0x20u
typedef struct {            /* FS_READDIR entry: 272 bytes (v1), 280 (v2, 0.16.7) */
    u32 size;               /* the bytes written: 272 or 280 */
    u32 attr;               /* TWEAK_FATTR_* (the FAT attribute byte) */
    u64 file_size;
    char name[256];         /* UTF-8, NUL-terminated */
    u64 cookie;             /* v2: pass back with TWEAK_READDIR_COOKIE to resume after this
                             * entry (0 from a TweakFS listing by index) */
} TweakDirEntry;
_Static_assert(sizeof(TweakDirEntry) == 280, "TweakDirEntry v2 is 280 bytes");
#define TWEAK_DIRENT_V1_SIZE 272u
/* FS_READDIR's index with this bit set is a cookie (its low 32 bits; 0 =
 * the start): the call returns the first entry after the one that cookie
 * came from. Unlike an index, a cookie is not shifted when entries are
 * removed, so a listing that removes as it goes sees every remaining
 * entry exactly once (0.16.7). */
#define TWEAK_READDIR_COOKIE (1ull << 32)

/* IMAGE_QUERY, 64 bytes, version 1. */
#define TWEAK_IMAGE_VERSION 1u
#define TWEAK_IMAGE_DLL 1u          /* IMAGE_FILE_DLL */
#define TWEAK_IMAGE_RELOCATABLE 2u  /* has base relocations */
#define TWEAK_IMAGE_IMPORTS 4u      /* has an import directory */
#define TWEAK_IMAGE_TLS 8u          /* has a TLS directory */
#define TWEAK_IMAGE_CLR 16u         /* .NET (CLR) metadata present */
#define TWEAK_IMAGE_DELAY_IMPORTS 32u
typedef struct {
    u32 size;
    u32 version;
    u64 image_base;          /* preferred base */
    u64 image_size;          /* SizeOfImage, page-rounded */
    u64 stack_reserve;
    u64 stack_commit;
    u32 entry_rva;           /* 0 when the image has no entry point */
    u32 flags;               /* TWEAK_IMAGE_* */
    u16 subsystem;           /* IMAGE_SUBSYSTEM_* (2 GUI, 3 console) */
    u16 sections;
    u16 characteristics;
    u16 dll_characteristics;
    u32 reserved;
} TweakImageInfo;
_Static_assert(sizeof(TweakImageInfo) == 64, "TweakImageInfo v1 is 64 bytes");

/* ---- M8 ---- */

/* PROCESS_SPAWN request, version 1. args/env are blocks of NUL-terminated
 * strings back to back. handles[i] is a caller handle duplicated into the
 * child with rights[i] (0 = the same rights; never wider). */
#define TWEAK_SPAWN_VERSION 1u
#define TWEAK_SPAWN_HANDLES 8u
#define TWEAK_SPAWN_STRINGS_MAX (60u << 10)
#define TWEAK_SPAWN_ARGS_MAX 256u
typedef struct {
    u32 size;
    u32 version;
    u32 flags;
    u32 nhandles;
    u64 args;
    u64 args_len;
    u64 env;
    u64 env_len;
    i64 handles[TWEAK_SPAWN_HANDLES];
    u32 rights[TWEAK_SPAWN_HANDLES];
    char name[16];
} TweakSpawn;
_Static_assert(sizeof(TweakSpawn) == 160, "TweakSpawn v1 is 160 bytes");

/* Startup block, version 1, read-only in the child; its address is in rdi
 * at the entry point (System V: the first argument). Pointers are child
 * addresses. handles[i] is the child's id for TweakSpawn.handles[i]. */
#define TWEAK_STARTUP_VERSION 1u
typedef struct {
    u32 size;
    u32 version;
    u64 pid;
    u64 image_base;
    u64 image_size;
    u64 stack_base;
    u64 stack_size;
    u32 argc;
    u32 envc;
    u64 argv;
    u64 envp;
    u32 nhandles;
    u32 flags;
    i64 handles[TWEAK_SPAWN_HANDLES];
    u64 reserved[4];
} TweakStartup;
_Static_assert(sizeof(TweakStartup) == 176, "TweakStartup v1 is 176 bytes");
#define TWEAK_NATIVE_STACK (1ULL << 20)

/* Pipes: PIPE_CREATE writes {read end, write end}. */
#define TWEAK_PIPE_BYTES (16u << 10)

/* Keyboard events (INPUT_READ), 8 bytes. usage is a USB HID keyboard usage
 * (page 7); mods is the modifier state after this event. */
#define TWEAK_MOD_SHIFT 1u
#define TWEAK_MOD_CTRL 2u
#define TWEAK_MOD_ALT 4u
#define TWEAK_MOD_GUI 8u
#define TWEAK_MOD_CAPS 16u
#define TWEAK_MOD_NUM 32u /* 0.17.1: Num Lock is on (it starts off) */
typedef struct {
    u16 usage;
    u8 pressed;
    u8 mods;
    u32 time;   /* tick of the event */
} TweakKeyEvent;
_Static_assert(sizeof(TweakKeyEvent) == 8, "TweakKeyEvent v1 is 8 bytes");

/* INPUT_INFO: counters of the input drivers, for diagnosing a keyboard
 * that does nothing on real hardware. 32 bytes, version 1. */
typedef struct {
    u32 size, version;
    u32 ps2_present;   /* an i8042 controller answered */
    u32 ps2_irqs;      /* keyboard interrupts (IRQ 1) taken */
    u32 ps2_bytes;     /* bytes read from the keyboard port (interrupt or poll) */
    u32 usb_keyboards; /* USB boot keyboards in use */
    u32 usb_mice;
    u32 keys;          /* key events queued for programs */
} TweakInputInfo;
_Static_assert(sizeof(TweakInputInfo) == 32, "TweakInputInfo v1 is 32 bytes");

/* INPUT_OPEN devices. */
#define TWEAK_INPUT_KEYBOARD 0u
#define TWEAK_INPUT_POINTER 1u /* M12: mice (USB HID) */

/* Pointer events (INPUT_READ on a pointer handle), 16 bytes: relative
 * motion in device counts (x right, y down), wheel steps (positive = away
 * from the user) and the buttons held after this event. */
#define TWEAK_BUTTON_LEFT 1u
#define TWEAK_BUTTON_RIGHT 2u
#define TWEAK_BUTTON_MIDDLE 4u
/* 0.20.2: flags. ABSOLUTE: dx and dy are a position, 0..32767 across the
 * screen (a USB tablet: what a VM's VNC console moves, so the pointer is
 * where the viewer's cursor is), not motion. */
#define TWEAK_POINTER_ABSOLUTE 1u
#define TWEAK_POINTER_ABS_MAX 32767
typedef struct {
    i32 dx;
    i32 dy;
    i16 wheel;
    u8 buttons;
    u8 flags;   /* TWEAK_POINTER_* (0.20.2; 0 before) */
    u32 time;   /* tick of the newest motion merged into it */
} TweakPointerEvent;
_Static_assert(sizeof(TweakPointerEvent) == 16, "TweakPointerEvent v1 is 16 bytes");

/* DISPLAY_INFO, 32 bytes. format: 1 = a u32 pixel is 0x00RRGGBB,
 * 2 = it is 0x00BBGGRR. */
#define TWEAK_DISPLAY_VERSION 1u
typedef struct {
    u32 size;
    u32 version;
    u32 width;
    u32 height;
    u32 pitch;   /* bytes per scanline */
    u32 format;
    u64 bytes;
} TweakDisplayInfo;
_Static_assert(sizeof(TweakDisplayInfo) == 32, "TweakDisplayInfo v1 is 32 bytes");

/* ---- M9 ---- */

/* FS_OPEN flags. Without WRITE a handle gets READ|QUERY (as in M7). */
#define TWEAK_OPEN_WRITE 1u     /* handle also gets WRITE (writable volume) */
#define TWEAK_OPEN_CREATE 2u    /* create the file if it is missing */
#define TWEAK_OPEN_TRUNCATE 4u  /* set the size to 0 */
#define TWEAK_OPEN_EXCLUSIVE 8u /* with CREATE: fail with EXIST if present */

typedef struct {            /* FS_STAT, 32 bytes */
    u32 size;
    u32 type;               /* 1 file, 2 directory */
    u64 bytes;              /* file size, 0 for a directory */
    u64 mtime;              /* seconds since the Unix epoch (0: unknown) */
    u64 id;                 /* stable per-volume file id */
} TweakStat;
_Static_assert(sizeof(TweakStat) == 32, "TweakStat v1 is 32 bytes");

/* FS_SNAPSHOT_ROLLBACK flags. */
#define TWEAK_ROLLBACK_AT_BOOT 1u /* at the next mount instead of now; id 0 cancels */
#define TWEAK_ROLLBACK_TRIAL 2u   /* M11: only if no boot is confirmed within a4 (1..8) boots; id 0 ends it */
#define TWEAK_TRIAL_MAX 8u

#define TWEAK_SNAPSHOT_SCHEDULED 1u /* TweakSnapshot.flags: rollback at the next mount */
#define TWEAK_SNAPSHOT_TRIAL 2u     /* M11: fallback of the running trial; bits 8-15 = boots left */

typedef struct {            /* FS_SNAPSHOT_LIST, 104 bytes */
    u32 size;
    u32 flags;              /* TWEAK_SNAPSHOT_* */
    u64 id;                 /* stable, never reused on the volume */
    u64 generation;         /* the volume commit that created it */
    u64 time;               /* seconds since the Unix epoch (0: unknown) */
    u64 blocks;             /* 4 KiB blocks it referenced when taken */
    char name[64];          /* NUL-terminated */
} TweakSnapshot;
_Static_assert(sizeof(TweakSnapshot) == 104, "TweakSnapshot v1 is 104 bytes");

int tweak_syscall_supported(u64 id);

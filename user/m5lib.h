#pragma once
#include "m4lib.h"

/* M5 native ABI (syscalls 48-70) for the ring-3 acceptance workload. */

#define TWEAK_WAIT_ALL 1u
#define TWEAK_WAIT_ALERTABLE 2u
#define TWEAK_WAIT_ABANDONED 0x80u
#define TWEAK_WAIT_IO_COMPLETION 0xC0u
#define TWEAK_MUTEX_OWNED 1u
#define TWEAK_THREAD_SUSPENDED 1u
#define TWEAK_SECTION_IMAGE 1u
#define TWEAK_HANDLE_MUTEX 8
#define TWEAK_HANDLE_FILE 9
#define TWEAK_HANDLE_COMPLETION 10
#define TWEAK_RIGHT_SIGNAL 64u
#define TWEAK_RIGHT_SUSPEND 512u
#define TWEAK_RIGHT_CONTEXT 1024u
#define TWEAK_RIGHT_ALERT 2048u

#define TWEAK_NS_EVENT 4u
#define TWEAK_NS_SEMAPHORE 5u
#define TWEAK_NS_SECTION 6u
#define TWEAK_NS_MUTEX 7u
#define TWEAK_NS_OPEN_IF_EXISTS 1u

#define TWEAK_CONTEXT_VERSION 1u
#define TWEAK_CONTEXT_CONTROL 1u
#define TWEAK_CONTEXT_INTEGER 2u
#define TWEAK_CONTEXT_SEGMENTS 4u
#define TWEAK_CONTEXT_FLOATING 8u
#define TWEAK_CONTEXT_XSTATE 16u

typedef struct {
    unsigned int size, version, flags, reserved0;
    unsigned long rip, rsp, rflags;
    unsigned long rax, rbx, rcx, rdx, rsi, rdi, rbp;
    unsigned long r8, r9, r10, r11, r12, r13, r14, r15;
    unsigned long fs_base, gs_base, xstate_mask, reserved1[3];
    unsigned char fxsave[512];
    unsigned char ymm_hi[256];
    unsigned char reserved2[48];
} TweakThreadContext;

typedef struct {
    unsigned int size, version;
    unsigned long routine, args[3];
    unsigned long rip, rsp, rflags;
    unsigned long rax, rbx, rcx, rdx, rsi, rdi, rbp;
    unsigned long r8, r9, r10, r11, r12, r13, r14, r15;
    unsigned long reserved[3];
} TweakApcRecord;

typedef struct { unsigned long size, capacity; } TweakFileInfo;
typedef struct { unsigned long key; long status; unsigned long info, reserved; } TweakIoCompletion;
#define TWEAK_IO_READ 1u
#define TWEAK_IO_WRITE 2u
#define TWEAK_IO_REQUEST_VERSION 1u
typedef struct {
    unsigned int size, version, op, flags;
    long file, completion;
    unsigned long buffer, length, offset, key;
} TweakIoRequest;

long tweak_handle_limit(unsigned long limit);
long tweak_wait_multiple(const long *ids, unsigned long count, unsigned long timeout, unsigned long flags);
long tweak_mutex_create(unsigned long flags);
long tweak_mutex_release(long h);
long tweak_thread_suspend(long h);
long tweak_thread_resume(long h);
long tweak_thread_terminate(long h, long status);
long tweak_thread_get_context(long h, TweakThreadContext *c, unsigned long size);
long tweak_thread_set_context(long h, const TweakThreadContext *c, unsigned long size);
long tweak_apc_dispatcher(void *entry);
long tweak_apc_queue(long h, void *routine, unsigned long a0, unsigned long a1, unsigned long a2);
long tweak_apc_return(const TweakApcRecord *rec);
long tweak_ns_create(const char *name, unsigned long len, unsigned long cls, unsigned long flags, unsigned long a0,
                     unsigned long a1);
long tweak_ns_open(const char *name, unsigned long len, unsigned long cls, unsigned long rights);
long tweak_file_create(unsigned long initial, unsigned long cap);
long tweak_file_read(long h, void *buf, unsigned long len, unsigned long offset);
long tweak_file_write(long h, const void *buf, unsigned long len, unsigned long offset);
long tweak_file_query(long h, TweakFileInfo *info);
long tweak_completion_create(void);
long tweak_completion_post(long h, unsigned long key, long status, unsigned long info);
long tweak_completion_get(long h, TweakIoCompletion *rec, unsigned long timeout);
long tweak_io_submit(const TweakIoRequest *req);
long tweak_io_cancel(long h, unsigned long request_id);

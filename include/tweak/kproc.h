#pragma once

#include "tweak/arch.h"
#include "tweak/frame.h"
#include "tweak/handle.h"
#include "tweak/io.h"
#include "tweak/kobject.h"
#include "tweak/port.h"
#include "tweak/sched.h"
#include "tweak/syscall.h"
#include "tweak/vm.h"

/* Kernel-internal process and thread model (M4). Not a user ABI.
 *
 * PROCESS != THREAD. A Process owns the address space, VM regions, handle
 * table, identity, parent link and exit state. A Thread owns its scheduling
 * state, saved user frame, kernel stack, FP/SIMD image, FS/GS bases, wait
 * blocks, exit state and exception-delivery state. Every thread record holds
 * one reference to its process, so a process record outlives its threads.
 *
 * Thread states reuse the scheduler's PROC_* values: UNUSED (free record),
 * READY, RUNNING, BLOCKED, DEAD (terminated; record retained while handles
 * or waiters reference it).
 */

#define PROC_CAP 32 /* accept.c keeps 32-bit slot masks */
#define THREAD_CAP 1024 /* Chromium (the Claude app): ~400 threads in its processes (was 512, before that 128) */
#define PROC_THREAD_MAX 256 /* was 64 */
_Static_assert(THREAD_CAP <= SCHED_SLOTS_MAX, "the scheduler takes the whole thread table");
#define KSTACK_BYTES 16384u
#define THREAD_APC_MAX 32u

typedef struct {
    u64 routine;
    u64 args[3];
} ApcEntry;

/* Disjoint identifier ranges that fit Windows' 32-bit DWORD ids:
 * PIDs 1..0x3FFFFFFF, TIDs 0x40000000..0x7FFFFFFF. Never reused in a boot. */
#define TWEAK_PID_MAX 0x3FFFFFFFULL
#define TWEAK_TID_BASE 0x40000000ULL
#define TWEAK_TID_MAX 0x7FFFFFFFULL

enum { PSTATE_FREE = 0, PSTATE_LIVE = 1, PSTATE_DYING = 2, PSTATE_DEAD = 3 };
enum { WK_NONE = 0, WK_SLEEP = 1, WK_OBJECTS = 2, WK_RECV = 3, WK_CHILD = 4, WK_COMPLETION = 5 };

typedef struct {
    u8 kind;
    u8 count;
    u8 has_timeout;
    u8 all; /* WK_OBJECTS: wait-all */
    u8 alertable; /* a queued user APC ends the wait with WAIT_IO_COMPLETION */
    u8 pad[3];
    int port;   /* WK_RECV: port slot */
    u32 len;    /* WK_RECV: receive capacity */
    u64 user;   /* WK_RECV: destination user address */
    i64 handle; /* WK_CHILD: legacy WAIT handle consumed on completion */
    u64 start;
    u64 ticks;
    WaitBlock blocks[TWEAK_WAIT_MAX];
} ThreadWait;

typedef struct Process {
    KObject obj; /* signaled when DEAD */
    u64 pid;
    u8 state;
    u8 spawned;
    u8 orphaned;
    u8 verbose; /* M0-M3 acceptance logging */
    char name[16];
    u64 cr3;
    u64 entry;
    u64 image_base; /* M7: base of the main PE image; M8: of a native ELF */
    u64 image_size; /* M8 */
    u64 stack_base; /* M8: native stack reservation */
    u64 cpu_tsc;      /* CPU time (TSC cycles) its threads ran, kernel work included */
    u64 cpu_reported; /* cpu_tsc at the last CPU report */
    u32 pages; /* leaf + table pages charged to this address space */
    u32 nthreads; /* non-terminated threads */
    int parent_slot;
    u64 parent_pid;
    u64 origin_pid; /* creator's pid; kept after detach (tree termination) */
    i64 inherit_id;
    i64 exit_status;
    u32 exit_reason;
    u64 exit_detail;
    u64 exc_handler; /* process-wide user exception entry, or 0 */
    u64 apc_dispatcher; /* process-wide user APC entry, or 0 */
    HandleTable handles;
    VmSpace vm;
} Process;

typedef struct TWEAK_ALIGN(64) Thread {
    u8 fpu[ARCH_FPU_BYTES] TWEAK_ALIGN(64); /* FXSAVE/XSAVE image, first and 64-aligned */
    KObject obj; /* signaled when DEAD */
    u64 tid;
    u8 state;
    u8 in_exception;
    u8 pending_copy;
    /* 1: the deferred copy finishes a COMPLETION_GET (the syscall returns 0
     * and the record is not an IPC message); 0: a pipe/port receive (the
     * syscall returns the length and the message may carry handles). */
    u8 pending_is_completion;
    u8 urgent; /* THREAD_URGENT: picked before the others when it can run */
    Process *proc;
    u8 *kstack;
    u64 kstack_top;
    InterruptFrame *frame;
    u64 fs_base;
    u64 gs_base;
    u64 user_stack; /* initial stack pointer supplied at creation (metadata) */
    i64 exit_status;
    u32 exit_reason;
    u64 exit_detail;
    ThreadWait wait;
    u64 pending_user;
    u32 pending_len;
    u8 kbuf[PORT_MSG];
    KMutex *owned; /* mutexes this thread owns (abandoned at termination) */
    u32 suspend;   /* suspend count; > 0 never runs and never consumes */
    u8 apc_head;
    u8 apc_count;
    u8 apc_deliver; /* build an APC frame at the next return to user mode */
    u8 urgent_ticks; /* ticks an urgent thread has run since it last waited */
    ApcEntry apc[THREAD_APC_MAX]; /* user APC ring: plain values, no references */
} Thread;

/* An urgent thread that runs this many ticks without waiting takes turns with
 * the others until it waits: it cannot keep the machine to itself. */
#define URGENT_TICKS_MAX 5u

/* Accessors. */
u64 sched_idles(void);
Process *proc_current(void);
Thread *thread_current(void);
Process *proc_slot(int slot);
Thread *thread_slot(int slot);
int proc_index(const Process *p);
u32 proc_records_live(void);
u32 thread_records_live(void);

/* Creation. 0 or -TWEAK_ERR_*. Complete unwind on failure. */
Process *proc_create(const char *name, const void *image, u64 size, int spawned, int want_slot);
/* M7: stack bounds for PE processes (the exe's SizeOfStackReserve, clamped;
 * committed up front because there is no guard-page growth yet). */
#define PROC_IMAGE_STACK_MIN (64ULL << 10)
#define PROC_IMAGE_STACK_MAX (8ULL << 20)
struct Section;
Process *proc_create_image(const char *name, struct Section *exe, struct Section *ldr, int *err);
/* M8: a native process from a static ELF64 file (any file backend). */
Process *proc_create_elf(const char *name, KFile *f, int *err);
/* M8: builds the read-only TweakStartup block in c and points its first
 * thread's rdi at it. args/env are NUL-terminated string blocks. */
int proc_write_startup(Process *c, const u8 *args, u64 args_len, const u8 *env, u64 env_len, const i64 *handles,
                       u32 nhandles);
int thread_spawn(Process *p, u64 rip, u64 rsp, u64 arg, u64 fs, u64 gs, Thread **out);

/* Termination. process_kill stops every thread of p, tears down VM, the
 * address space and handles, then signals p. thread_exit_current ends the
 * caller (and its process when it is the last thread). Callers then switch. */
void process_kill(Process *p, i64 status, u32 reason, u64 detail);
void process_kill_descendants(Process *p, i64 status, Process *keep);
void thread_exit_current(i64 status);
/* Terminates one thread that belongs to a live process. Used to undo a
 * creation that could not be published; the process is left running. */
void thread_kill(Thread *t, i64 status, u32 reason, u64 detail);

/* Legacy anonymous-window helpers (zero-filled private pages). */
u64 proc_map_page(Process *p, u64 virt, u64 flags);
void proc_unmap_pages(Process *p, u64 base, u32 pages);

/* Blocking. Each records the wait on the current thread and marks it
 * BLOCKED; the syscall layer must then return sched_block_switch(frame). */
void wait_sleep(Thread *t, InterruptFrame *frame, u64 ticks);
/* all = 0: wait-any (result is the index, + TWEAK_WAIT_ABANDONED when that
 * acquisition was an abandoned mutex). all = 1: wait-all (result 0, or
 * TWEAK_WAIT_ABANDONED + the lowest abandoned index); the same object may
 * not appear twice (INVAL). Nothing is consumed unless the wait completes. */
int wait_objects(Thread *t, InterruptFrame *frame, KObject **objs, u32 count, u64 timeout, int all, int alertable,
                 int *blocked);
int wait_recv(Thread *t, InterruptFrame *frame, int port, u64 user, u32 len);
/* Blocks on a completion queue; dequeues one record to user at wake time. */
int wait_completion(Thread *t, InterruptFrame *frame, KCompletion *c, u64 user);
int wait_child(Thread *t, InterruptFrame *frame, Process *child, i64 handle);

InterruptFrame *sched_switch(InterruptFrame *frame, int keep_ready);
/* Kernel entry bookkeeping: live-stack note, deferred stack reclaim. */
void sched_kernel_entry(void);
/* Creates the boot workload and returns the first thread's frame. */
InterruptFrame *process_boot(void);
/* Activates scheduling and adopts the first READY thread. */
InterruptFrame *sched_start(void);
/* FS/GS base access that honours the live hardware copy. */
void thread_sync_tls(Thread *t);
void thread_set_tls(Thread *t, u32 which, u64 base);
/* M5 thread control. All return 0 / a documented value or -TWEAK_ERR_*. */
int thread_suspend(Thread *t, u32 *prev);
int thread_resume(Thread *t, u32 *prev);
/* Queues a user APC; wakes the target if it is in an alertable wait. */
int thread_queue_apc(Thread *t, u64 routine, const u64 args[3]);
/* Drops every queued APC of p's threads (dispatcher cleared). */
void process_flush_apcs(Process *p);
/* Builds the APC frame on the user stack if one is due. Returns 0, or -1
 * when the record cannot be written (the caller terminates the process). */
int thread_deliver_apc(Thread *t, InterruptFrame *f);
/* Live FP image of t into t->fpu, and back to hardware after an edit. */
void thread_sync_fpu(Thread *t);
void thread_load_fpu(Thread *t);
/* Forces the next same-frame syscall return through IRETQ (full restore). */
void sched_force_iret(void);
/* Releases one handle-table entry's reference (MAP entries own no object). */
void handle_release(Process *owner, const HandleEnt *ent);
/* Close by id with object release; 0 or -1. */
int proc_handle_close(Process *p, i64 id);

/* Syscall layer entry (kernel/core/syscall.c). */
InterruptFrame *syscall_dispatch(InterruptFrame *frame);

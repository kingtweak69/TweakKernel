/* M4 host harness: production process/thread lifecycle, scheduler, waits,
 * events, semaphores, handles, VM, sections, exceptions and the syscall
 * dispatcher, driven through syscall_dispatch() and process_resume_frame()
 * exactly as the entry assembly would. Hardware is simulated in kstubs.c. */
#include "kstubs.h"

#include "tweak/accept.h"
#include "tweak/arch.h"
#include "tweak/heap.h"
#include "tweak/kproc.h"
#include "tweak/layout.h"
#include "tweak/pmm.h"
#include "tweak/process.h"
#include "tweak/string.h"
#include "tweak/userva.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern const unsigned char user_m4_child_elf[];
extern const unsigned int user_m4_child_elf_len;
int syscall_sysret_ok(u64 rip, u64 rflags, u64 cs);

static int passed, failed;
#define CHECK(c)                                                                                                       \
    do {                                                                                                               \
        if (c)                                                                                                         \
            passed++;                                                                                                  \
        else {                                                                                                         \
            failed++;                                                                                                  \
            printf("FAIL line %d: %s\n", __LINE__, #c);                                                                \
        }                                                                                                              \
    } while (0)

#define RW (TWEAK_PROT_READ | TWEAK_PROT_WRITE)
#define RX (TWEAK_PROT_READ | TWEAK_PROT_EXEC)
#define ENTRY 0x400000ULL
#define STACK 0x7FF000ULL
#define INF TWEAK_WAIT_INFINITE

/* ------------------------------------------------------------- helpers */

static i64 sys6(u64 num, u64 a0, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5) {
    Thread *t = thread_current();
    if (!t || t->state != PROC_RUNNING) {
        printf("harness: no running thread for syscall %llu\n", (unsigned long long)num);
        abort();
    }
    InterruptFrame *f = t->frame;
    f->rax = num;
    f->rdi = a0;
    f->rsi = a1;
    f->rdx = a2;
    f->r10 = a3;
    f->r8 = a4;
    f->r9 = a5;
    syscall_dispatch(f);
    return (i64)f->rax;
}
#define SYS0(n) sys6((n), 0, 0, 0, 0, 0, 0)
#define SYS1(n, a) sys6((n), (u64)(a), 0, 0, 0, 0, 0)
#define SYS2(n, a, b) sys6((n), (u64)(a), (u64)(b), 0, 0, 0, 0)
#define SYS3(n, a, b, c) sys6((n), (u64)(a), (u64)(b), (u64)(c), 0, 0, 0)

/* A syscall after which the caller's frame may be gone (exit). */
static void sys_gone(u64 num, u64 a0) {
    Thread *t = thread_current();
    InterruptFrame *f = t->frame;
    f->rax = num;
    f->rdi = a0;
    syscall_dispatch(f);
}

static Thread *me(void) { return thread_current(); }

/* The kernel halts when the last thread is gone; the simulated HLT unwinds here. */
#define EXPECT_HALT(stmt)                                                                                              \
    do {                                                                                                               \
        jmp_buf j_;                                                                                                    \
        jmp_buf *old_ = sim_halt_jmp;                                                                                  \
        sim_halt_jmp = &j_;                                                                                            \
        int h_ = setjmp(j_);                                                                                           \
        if (!h_) {                                                                                                     \
            stmt;                                                                                                      \
        }                                                                                                              \
        sim_halt_jmp = old_;                                                                                           \
        CHECK(h_ == 1);                                                                                                \
    } while (0)

static void exc_return_terminate(u64 recp) {
    InterruptFrame *f = thread_current()->frame;
    f->rax = TWEAK_SYS_EXC_RETURN;
    f->rdi = recp;
    f->rsi = TWEAK_EXC_TERMINATE;
    syscall_dispatch(f);
}

/* Yields until t runs. */
static int run_as(Thread *t) {
    for (int i = 0; i < 4 * THREAD_CAP; i++) {
        if (thread_current() == t) return 1;
        SYS0(TWEAK_SYS_YIELD);
    }
    return thread_current() == t;
}

/* Timer interrupt in ring 3 on the current thread. */
static void tick(void) {
    Thread *t = thread_current();
    sim_ticks++;
    t->frame->vector = 32;
    process_resume_frame(t->frame);
}

/* Host memory mapped into p at the same virtual address, so the production
 * copy routines validate the real page walk and then touch host bytes. */
static u8 *g_ubufs[64];
static int g_nubufs;

static u8 *ubuf(Process *p, u64 bytes) {
    bytes = (bytes + 4095) & ~4095ULL;
    u8 *b = aligned_alloc(4096, bytes);
    if (!b || (u64)(uptr)b >= TWEAK_USER_LIMIT || g_nubufs == 64) abort();
    g_ubufs[g_nubufs++] = b;
    memset(b, 0, bytes);
    for (u64 off = 0; off < bytes; off += 4096) {
        u64 phys = pmm_alloc();
        arch_user_charge(&p->pages);
        if (arch_user_map4k(p->cr3, (u64)(uptr)b + off, phys, TWEAK_VMM_USER | TWEAK_VMM_WRITE | TWEAK_VMM_NX))
            abort();
        arch_user_charge(0);
        p->pages++;
    }
    return b;
}

/* Kernel view of a committed user page. */
static u8 *upage(Process *p, u64 va) {
    u64 leaf = 0;
    if (arch_user_probe(p->cr3, va & ~0xFFFULL, &leaf, 0) != 0) return 0;
    return (u8 *)arch_page_pointer(leaf & 0x000FFFFFFFFFF000ULL, 1) + (va & 0xFFF);
}

static Thread *thread_by_tid(u64 tid) {
    for (int i = 0; i < THREAD_CAP; i++) {
        Thread *t = thread_slot(i);
        if (t->state != PROC_UNUSED && t->tid == tid) return t;
    }
    return 0;
}

static Thread *thread_of_handle(Process *p, i64 h) {
    HandleEnt e;
    if (handle_get(&p->handles, h, &e) || e.type != HANDLE_THREAD) return 0;
    return (Thread *)(uptr)((u8 *)e.obj - __builtin_offsetof(Thread, obj));
}

static i64 spawn_thread(void) { return sys6(TWEAK_SYS_THREAD_CREATE, ENTRY, STACK, 7, 0, 0, 0); }

static long g_baseline_frames;

/* Kills every process and checks that all records and frames are gone. */
static void reset_world(const char *label) {
    for (int i = 0; i < PROC_CAP; i++) {
        Process *p = proc_slot(i);
        if (p->state == PSTATE_LIVE) process_kill(p, 0, TWEAK_EXIT_KILLED, 0);
    }
    int clean = proc_records_live() == 0 && thread_records_live() == 0 && sync_live_events() == 0 &&
                sync_live_semaphores() == 0 && section_live_count() == 0 && port_live_count() == 0 &&
                sim_live == g_baseline_frames && !accept_page_leak();
    if (!clean) {
        printf("reset %s: procs=%u threads=%u ev=%u sem=%u sec=%u ports=%u frames=%ld/%ld\n", label,
               proc_records_live(), thread_records_live(), sync_live_events(), sync_live_semaphores(),
               section_live_count(), port_live_count(), sim_live, g_baseline_frames);
    }
    CHECK(clean);
    /* Host backing of user buffers is unmapped with its process; release it. */
    while (g_nubufs) free(g_ubufs[--g_nubufs]);
}

static Process *start(const char *name) {
    Process *p = proc_create(name, user_m4_child_elf, user_m4_child_elf_len, 1, -1);
    if (!p) abort();
    sched_start();
    return p;
}

/* ------------------------------------------------------- thread model */

static void test_thread_model(void) {
    Process *p = start("t-model");
    Thread *t0 = me();
    CHECK(t0 && t0->proc == p && p->nthreads == 1 && t0->tid == TWEAK_TID_BASE);
    CHECK(SYS0(TWEAK_SYS_PROCESS_SELF) == (i64)p->pid && SYS0(TWEAK_SYS_THREAD_SELF) == (i64)t0->tid);
    CHECK(p->pid < TWEAK_TID_BASE);
    /* Malformed creation leaves nothing behind. */
    u32 before = thread_records_live();
    CHECK(sys6(TWEAK_SYS_THREAD_CREATE, 0, STACK, 0, 0, 0, 0) == -TWEAK_ERR_INVAL);
    CHECK(sys6(TWEAK_SYS_THREAD_CREATE, TWEAK_KERNEL_VMA, STACK, 0, 0, 0, 0) == -TWEAK_ERR_INVAL);
    CHECK(sys6(TWEAK_SYS_THREAD_CREATE, 0x800000000000ULL, STACK, 0, 0, 0, 0) == -TWEAK_ERR_INVAL);
    CHECK(sys6(TWEAK_SYS_THREAD_CREATE, ENTRY, 0, 0, 0, 0, 0) == -TWEAK_ERR_INVAL);
    CHECK(sys6(TWEAK_SYS_THREAD_CREATE, ENTRY, STACK + 4, 0, 0, 0, 0) == -TWEAK_ERR_INVAL);
    CHECK(sys6(TWEAK_SYS_THREAD_CREATE, ENTRY, 0xFFFFFFFFFFFFF000ULL, 0, 0, 0, 0) == -TWEAK_ERR_INVAL);
    CHECK(sys6(TWEAK_SYS_THREAD_CREATE, ENTRY, STACK, 0, 2, 0, 0) == -TWEAK_ERR_INVAL); /* bit 0 is CREATE_SUSPENDED since M5 */
    CHECK(sys6(TWEAK_SYS_THREAD_CREATE, ENTRY, STACK, 0, 0, TWEAK_HHDM_BASE, 0) == -TWEAK_ERR_INVAL);
    CHECK(sys6(TWEAK_SYS_THREAD_CREATE, ENTRY, STACK, 0, 0, 0, 0x800000000000ULL) == -TWEAK_ERR_INVAL);
    CHECK(thread_records_live() == before && p->nthreads == 1);
    /* Two threads share the address space and the handle table. */
    i64 h1 = sys6(TWEAK_SYS_THREAD_CREATE, ENTRY, STACK, 0x55, 0, 0x1000, 0x2000);
    CHECK(h1 > 0);
    Thread *t1 = thread_of_handle(p, h1);
    CHECK(t1 && t1->proc == p && t1->state == PROC_READY && t1->tid == t0->tid + 1 && p->nthreads == 2);
    CHECK(t1->frame->rip == ENTRY && t1->frame->rsp == STACK && t1->frame->rdi == 0x55 &&
          t1->frame->cs == TWEAK_USER_CS && t1->frame->ss == TWEAK_USER_SS && t1->frame->rflags == 0x202 &&
          t1->frame->rax == 0 && t1->frame->rbx == 0);
    CHECK(t1->fs_base == 0x1000 && t1->gs_base == 0x2000 && t1->obj.refs == 2);
    i64 ev = SYS1(TWEAK_SYS_EVENT_CREATE, 0);
    CHECK(ev > 0 && run_as(t1));
    CHECK(SYS1(TWEAK_SYS_EVENT_SET, ev) == 0 && SYS0(TWEAK_SYS_THREAD_SELF) == (i64)t1->tid);
    CHECK(SYS0(TWEAK_SYS_PROCESS_SELF) == (i64)p->pid);
    CHECK(run_as(t0) && SYS2(TWEAK_SYS_WAIT_ONE, ev, 0) == 0);
    /* Stale ids: close bumps the generation; the record lives on while alive. */
    CHECK(SYS1(TWEAK_SYS_CLOSE, h1) == 0 && SYS1(TWEAK_SYS_CLOSE, h1) == -TWEAK_ERR_BADH);
    CHECK(SYS2(TWEAK_SYS_WAIT_ONE, h1, 0) == -TWEAK_ERR_BADH && t1->state == PROC_READY && t1->obj.refs == 1);
    /* THREAD_EXIT of a non-last thread leaves the process running and frees the
     * unreferenced record; the TID is never reissued. */
    u64 old_tid = t1->tid;
    CHECK(run_as(t1));
    sys_gone(TWEAK_SYS_THREAD_EXIT, 9);
    CHECK(me() == t0 && p->state == PSTATE_LIVE && p->nthreads == 1 && thread_by_tid(old_tid) == 0);
    i64 h2 = spawn_thread();
    Thread *t2 = thread_of_handle(p, h2);
    CHECK(h2 > 0 && h2 != h1 && t2 && t2->tid == old_tid + 1);
    CHECK(SYS1(TWEAK_SYS_CLOSE, h2) == 0 && SYS1(TWEAK_SYS_CLOSE, ev) == 0);
    /* Per-process limit, then global records are released by process exit. */
    int made = 1;
    i64 last = 0;
    while ((last = spawn_thread()) > 0) {
        made++;
        CHECK(SYS1(TWEAK_SYS_CLOSE, last) == 0);
    }
    CHECK(last == -TWEAK_ERR_NOMEM && made + 1 == PROC_THREAD_MAX && p->nthreads == PROC_THREAD_MAX);
    reset_world("model");
}

/* ------------------------------------------------ exit, join, teardown */

static void test_lifecycle(void) {
    Process *p = start("t-life");
    Thread *t0 = me();
    i64 h1 = spawn_thread();
    Thread *t1 = thread_of_handle(p, h1);
    /* Join: t0 blocks on t1, t1 exits with a status. */
    CHECK(SYS2(TWEAK_SYS_WAIT_ONE, h1, 0) == TWEAK_WAIT_TIMEOUT);
    SYS2(TWEAK_SYS_WAIT_ONE, h1, INF);
    CHECK(t0->state == PROC_BLOCKED && me() == t1 && t1->obj.refs == 3); /* alive + handle + waiter */
    sys_gone(TWEAK_SYS_THREAD_EXIT, (u64)-7);
    CHECK(me() == t0 && t0->frame->rax == 0 && t1->state == PROC_DEAD && t1->obj.refs == 1);
    u8 *buf = ubuf(p, 4096);
    TweakExitInfo *info = (TweakExitInfo *)buf;
    CHECK(SYS3(TWEAK_SYS_EXIT_INFO, h1, info, 31) == -TWEAK_ERR_INVAL);
    CHECK(SYS3(TWEAK_SYS_EXIT_INFO, h1, info, 64) == 0 && info->size == 32 && info->status == -7 &&
          info->reason == TWEAK_EXIT_NORMAL && info->id == t1->tid);
    CHECK(SYS3(TWEAK_SYS_EXIT_INFO, h1, TWEAK_KERNEL_VMA, 32) == -TWEAK_ERR_FAULT);
    CHECK(t1->kstack == 0 && t1->frame == 0);
    int scrubbed = 1;
    for (int i = 0; i < 512; i++) scrubbed &= t1->fpu[i] == 0;
    CHECK(scrubbed);
    CHECK(SYS1(TWEAK_SYS_CLOSE, h1) == 0 && t1->state == PROC_UNUSED && t1->obj.refs == 0);
    /* Process exit with blocked, sleeping and runnable threads. */
    i64 ev = SYS1(TWEAK_SYS_EVENT_CREATE, TWEAK_EVENT_MANUAL);
    i64 ha = spawn_thread(), hb = spawn_thread(), hc = spawn_thread();
    Thread *ta = thread_of_handle(p, ha), *tb = thread_of_handle(p, hb), *tc = thread_of_handle(p, hc);
    CHECK(run_as(ta));
    SYS2(TWEAK_SYS_WAIT_ONE, ev, INF);
    CHECK(ta->state == PROC_BLOCKED);
    CHECK(run_as(tb));
    SYS1(TWEAK_SYS_SLEEP, 1000);
    CHECK(tb->state == PROC_BLOCKED && run_as(t0));
    HandleEnt e;
    CHECK(handle_get(&p->handles, ev, &e) == 0);
    KObject *evo = e.obj;
    CHECK(evo->refs == 2 && evo->wait_head != 0);
    /* Another process observes p and one of its threads. */
    Process *q = proc_create("t-obs", user_m4_child_elf, user_m4_child_elf_len, 1, -1);
    CHECK(q != 0 && kobj_ref(&p->obj) == 0 && kobj_ref(&tc->obj) == 0);
    i64 qp = handle_install(&q->handles, HANDLE_PROC, (u64)proc_index(p), p->pid, &p->obj,
                            HANDLE_RIGHT_WAIT | HANDLE_RIGHT_QUERY);
    i64 qt = handle_install(&q->handles, HANDLE_THREAD, 0, tc->tid, &tc->obj, HANDLE_RIGHT_WAIT);
    CHECK(qp > 0 && qt > 0);
    Thread *q0 = 0;
    for (int i = 0; i < THREAD_CAP; i++)
        if (thread_slot(i)->proc == q) q0 = thread_slot(i);
    long frames_before = sim_live;
    u32 held = p->pages;
    sys_gone(TWEAK_SYS_EXIT, 5);
    CHECK(p->state == PSTATE_DEAD && p->nthreads == 0 && p->cr3 == 0 && p->exit_status == 5);
    CHECK(ta->state == PROC_UNUSED && tb->state == PROC_UNUSED); /* no handles left: freed */
    CHECK(tc->state == PROC_DEAD && tc->exit_reason == TWEAK_EXIT_KILLED && tc->exit_status == 5);
    CHECK(sim_live == frames_before - (long)held);
    CHECK(sync_live_events() == 0 && thread_current() == q0);
    CHECK(SYS2(TWEAK_SYS_WAIT_ONE, qp, 0) == 0 && SYS2(TWEAK_SYS_WAIT_ONE, qt, 0) == 0);
    u8 *qb = ubuf(q, 4096);
    TweakExitInfo *qi = (TweakExitInfo *)qb;
    CHECK(SYS3(TWEAK_SYS_EXIT_INFO, qp, qi, 32) == 0 && qi->status == 5 && qi->reason == TWEAK_EXIT_NORMAL &&
          qi->id == p->pid);
    CHECK(SYS3(TWEAK_SYS_EXIT_INFO, qt, qi, 32) == -TWEAK_ERR_PERM);
    CHECK(SYS1(TWEAK_SYS_CLOSE, qt) == 0 && proc_records_live() == 2);
    CHECK(SYS1(TWEAK_SYS_WAIT, qp) == 5 && proc_records_live() == 1); /* legacy wait reaps */
    reset_world("lifecycle");
}

/* ------------------------------------------------------- TLS and FPU */

static void test_tls_fpu(void) {
    Process *p = start("t-state");
    Thread *t0 = me();
    i64 h1 = spawn_thread();
    Thread *t1 = thread_of_handle(p, h1);
    CHECK(sim_fs == 0 && sim_kgs == 0);
    CHECK(SYS2(TWEAK_SYS_TLS_SET, TWEAK_TLS_FS, 0x10000) == 0 && sim_fs == 0x10000);
    CHECK(SYS2(TWEAK_SYS_TLS_SET, TWEAK_TLS_GS, 0x20000) == 0 && sim_kgs == 0x20000);
    CHECK(SYS2(TWEAK_SYS_TLS_SET, TWEAK_TLS_GS, TWEAK_USER_LIMIT) == -TWEAK_ERR_INVAL && sim_kgs == 0x20000);
    CHECK(SYS2(TWEAK_SYS_TLS_SET, TWEAK_TLS_FS, TWEAK_KERNEL_VMA) == -TWEAK_ERR_INVAL);
    CHECK(SYS2(TWEAK_SYS_TLS_SET, 2, 0) == -TWEAK_ERR_INVAL && SYS1(TWEAK_SYS_TLS_GET, 2) == -TWEAK_ERR_INVAL);
    /* FPU: t0 dirties its registers; t1 must start from the clean image. */
    memset(sim_fpu, 0xA1, sizeof(sim_fpu));
    CHECK(run_as(t1));
    CHECK(sim_fs == 0 && sim_kgs == 0);
    CHECK(sim_fpu[0] == 0x7F && sim_fpu[1] == 0x03 && sim_fpu[24] == 0x80 && sim_fpu[25] == 0x1F);
    int clean = 1;
    for (int i = 2; i < 512; i++) clean &= (i == 24 || i == 25) ? 1 : sim_fpu[i] == 0;
    CHECK(clean);
    memset(sim_fpu, 0xB2, sizeof(sim_fpu));
    CHECK(SYS2(TWEAK_SYS_TLS_SET, TWEAK_TLS_FS, 0x30000) == 0);
    tick(); /* preempted from an interrupt, not a syscall */
    CHECK(me() == t0 && sim_fpu[100] == 0xA1 && sim_fs == 0x10000 && sim_kgs == 0x20000);
    CHECK(SYS1(TWEAK_SYS_TLS_GET, TWEAK_TLS_FS) == 0x10000 && SYS1(TWEAK_SYS_TLS_GET, TWEAK_TLS_GS) == 0x20000);
    /* A user selector load can zero the live base; the kernel reads it back. */
    sim_fs = 0;
    CHECK(SYS1(TWEAK_SYS_TLS_GET, TWEAK_TLS_FS) == 0);
    CHECK(run_as(t1) && sim_fpu[7] == 0xB2 && sim_fs == 0x30000);
    CHECK(run_as(t0) && t0->fs_base == 0 && sim_fs == 0 && sim_fpu[7] == 0xA1);
    /* Exiting thread state is scrubbed and never restored into the next thread. */
    CHECK(run_as(t1));
    sys_gone(TWEAK_SYS_THREAD_EXIT, 0);
    CHECK(me() == t0 && sim_fpu[300] == 0xA1 && t1->fs_base == 0);
    CHECK(SYS1(TWEAK_SYS_CLOSE, h1) == 0);
    reset_world("tls-fpu");
}

/* ------------------------------------------- waits, events, semaphores */

static void test_waits(void) {
    Process *p = start("t-wait");
    Thread *t0 = me();
    u8 *buf = ubuf(p, 4096);
    i64 ev = SYS1(TWEAK_SYS_EVENT_CREATE, 0);
    i64 sem = SYS2(TWEAK_SYS_SEM_CREATE, 0, 3);
    CHECK(ev > 0 && sem > 0);
    CHECK(SYS1(TWEAK_SYS_EVENT_CREATE, 8) == -TWEAK_ERR_INVAL);
    CHECK(SYS2(TWEAK_SYS_SEM_CREATE, 4, 3) == -TWEAK_ERR_INVAL && SYS2(TWEAK_SYS_SEM_CREATE, 0, 0) == -TWEAK_ERR_INVAL);
    CHECK(SYS2(TWEAK_SYS_SEM_CREATE, 0, 0x80000000ULL) == -TWEAK_ERR_INVAL);
    Thread *w[3];
    i64 wh[3];
    for (int i = 0; i < 3; i++) {
        wh[i] = spawn_thread();
        w[i] = thread_of_handle(p, wh[i]);
    }
    /* FIFO: three waiters on an auto-reset event, one release per set. */
    for (int i = 0; i < 3; i++) {
        CHECK(run_as(w[i]));
        SYS2(TWEAK_SYS_WAIT_ONE, ev, INF);
        CHECK(w[i]->state == PROC_BLOCKED);
    }
    CHECK(me() == t0);
    HandleEnt e;
    handle_get(&p->handles, ev, &e);
    KObject *evo = e.obj;
    CHECK(evo->refs == 4);
    CHECK(SYS1(TWEAK_SYS_EVENT_SET, ev) == 0);
    CHECK(w[0]->state == PROC_READY && w[1]->state == PROC_BLOCKED && w[2]->state == PROC_BLOCKED);
    CHECK(SYS1(TWEAK_SYS_EVENT_SET, ev) == 0 && w[1]->state == PROC_READY && w[2]->state == PROC_BLOCKED);
    CHECK(evo->refs == 2 && ((KEvent *)evo)->state == 0);
    /* A sibling closing the handle cannot free an object being waited on. */
    CHECK(SYS1(TWEAK_SYS_CLOSE, ev) == 0 && evo->refs == 1 && w[2]->state == PROC_BLOCKED);
    CHECK(sync_live_events() == 1);
    /* Timeouts. */
    CHECK(SYS2(TWEAK_SYS_WAIT_ONE, sem, 0) == TWEAK_WAIT_TIMEOUT);
    SYS2(TWEAK_SYS_WAIT_ONE, sem, 3);
    CHECK(t0->state == PROC_BLOCKED);
    /* Run the ready waiters until only blocked threads remain; idle ticks expire t0. */
    while (me() != t0) {
        CHECK(me()->frame->rax == 0);
        SYS1(TWEAK_SYS_SLEEP, 1000);
    }
    CHECK(t0->frame->rax == TWEAK_WAIT_TIMEOUT);
    /* Semaphore counting, limits and consumption at signal time. */
    CHECK(SYS2(TWEAK_SYS_SEM_RELEASE, sem, 4) == -TWEAK_ERR_STATE);
    CHECK(SYS2(TWEAK_SYS_SEM_RELEASE, sem, 0) == -TWEAK_ERR_INVAL);
    CHECK(SYS2(TWEAK_SYS_SEM_RELEASE, sem, 2) == 0 && SYS2(TWEAK_SYS_SEM_RELEASE, sem, 1) == 2);
    CHECK(SYS2(TWEAK_SYS_SEM_RELEASE, sem, 1) == -TWEAK_ERR_STATE);
    for (int i = 0; i < 3; i++) CHECK(SYS2(TWEAK_SYS_WAIT_ONE, sem, 0) == 0);
    CHECK(SYS2(TWEAK_SYS_WAIT_ONE, sem, 0) == TWEAK_WAIT_TIMEOUT);
    /* WAIT_ANY: index of the first signaled entry; argument validation. */
    i64 ev2 = SYS1(TWEAK_SYS_EVENT_CREATE, TWEAK_EVENT_MANUAL | TWEAK_EVENT_SIGNALED);
    i64 *ids = (i64 *)buf;
    ids[0] = sem;
    ids[1] = ev2;
    CHECK(SYS3(TWEAK_SYS_WAIT_ANY, ids, 2, 0) == 1 && SYS3(TWEAK_SYS_WAIT_ANY, ids, 2, 0) == 1);
    CHECK(SYS3(TWEAK_SYS_WAIT_ANY, ids, 0, 0) == -TWEAK_ERR_INVAL);
    CHECK(SYS3(TWEAK_SYS_WAIT_ANY, ids, 9, 0) == -TWEAK_ERR_INVAL);
    CHECK(SYS3(TWEAK_SYS_WAIT_ANY, ids, 1ULL << 62, 0) == -TWEAK_ERR_INVAL);
    CHECK(SYS3(TWEAK_SYS_WAIT_ANY, buf + 4090, 2, 0) == -TWEAK_ERR_FAULT);
    CHECK(SYS3(TWEAK_SYS_WAIT_ANY, TWEAK_KERNEL_VMA, 1, 0) == -TWEAK_ERR_FAULT);
    ids[1] = 0x7777;
    CHECK(SYS3(TWEAK_SYS_WAIT_ANY, ids, 2, 0) == -TWEAK_ERR_BADH);
    /* Rights: a WAIT-only duplicate cannot signal; a SIGNAL-only one cannot wait. */
    i64 wonly = sys6(TWEAK_SYS_HANDLE_DUP, (u64)ev2, HANDLE_RIGHT_WAIT, 0, 0, 0, 0);
    i64 sonly = sys6(TWEAK_SYS_HANDLE_DUP, (u64)ev2, HANDLE_RIGHT_SIGNAL, 0, 0, 0, 0);
    CHECK(wonly > 0 && sonly > 0 && SYS1(TWEAK_SYS_EVENT_RESET, wonly) == -TWEAK_ERR_PERM);
    CHECK(SYS2(TWEAK_SYS_WAIT_ONE, sonly, 0) == -TWEAK_ERR_PERM && SYS1(TWEAK_SYS_EVENT_RESET, sonly) == 1);
    CHECK(SYS1(TWEAK_SYS_EVENT_SET, sem) == -TWEAK_ERR_BADH && SYS2(TWEAK_SYS_SEM_RELEASE, ev2, 1) == -TWEAK_ERR_BADH);
    /* Waiting on a port: level-triggered and non-consuming. */
    i64 port = SYS0(TWEAK_SYS_PORT);
    CHECK(SYS2(TWEAK_SYS_WAIT_ONE, port, 0) == TWEAK_WAIT_TIMEOUT);
    memcpy(buf + 100, "hi", 2);
    CHECK(SYS3(TWEAK_SYS_SEND, port, buf + 100, 2) == 2);
    CHECK(SYS2(TWEAK_SYS_WAIT_ONE, port, 0) == 0 && SYS2(TWEAK_SYS_WAIT_ONE, port, 0) == 0);
    CHECK(SYS3(TWEAK_SYS_RECV, port, buf + 200, 64) == 2 && buf[200] == 'h');
    i64 sendonly = sys6(TWEAK_SYS_DUP_PORT, (u64)port, HANDLE_RIGHT_SEND, 0, 0, 0, 0);
    CHECK(SYS2(TWEAK_SYS_WAIT_ONE, sendonly, 0) == -TWEAK_ERR_PERM);
    /* Exhaustion of the event pool is NOMEM with no partial handle. */
    reset_world("waits");
    p = start("t-pool");
    i64 hs[16];
    int n = 0;
    while (n < 16 && (hs[n] = SYS1(TWEAK_SYS_EVENT_CREATE, 0)) > 0) n++;
    CHECK(n == 16 && SYS1(TWEAK_SYS_EVENT_CREATE, 0) == -TWEAK_ERR_NOMEM && sync_live_events() == 16);
    /* Pool exhaustion with free handle slots: NOMEM and no handle installed. */
    CHECK(SYS1(TWEAK_SYS_CLOSE, hs[15]) == 0);
    KEvent *direct[EVENT_CAP];
    int d = 0;
    while (d < EVENT_CAP && (direct[d] = event_create(0, 0)) != 0) d++;
    CHECK(sync_live_events() == EVENT_CAP && handle_free_slots(&p->handles) == 1);
    CHECK(SYS1(TWEAK_SYS_EVENT_CREATE, 0) == -TWEAK_ERR_NOMEM && handle_free_slots(&p->handles) == 1);
    while (d) kobj_unref(&direct[--d]->obj);
    reset_world("event-pool");
}

/* -------------------------------------------- RECV and legacy WAIT fixes */

static void test_blocking_ownership(void) {
    Process *p = start("t-own");
    Thread *t0 = me();
    u8 *buf = ubuf(p, 4096);
    i64 port = SYS0(TWEAK_SYS_PORT);
    i64 h1 = spawn_thread();
    Thread *t1 = thread_of_handle(p, h1);
    /* t0 blocks in RECV; t1 closes the only handle. The waiter's reference
     * keeps the queue alive (M3 assumed a single thread per process). */
    SYS3(TWEAK_SYS_RECV, port, buf, 64);
    CHECK(t0->state == PROC_BLOCKED && me() == t1);
    CHECK(SYS1(TWEAK_SYS_CLOSE, port) == 0 && port_live_count() == 1);
    i64 port2 = SYS0(TWEAK_SYS_PORT);
    CHECK(port2 > 0 && port_live_count() == 2);
    CHECK(SYS1(TWEAK_SYS_CLOSE, port2) == 0 && port_live_count() == 1);
    /* Delivery into a buffer that was unmapped while blocked returns FAULT. */
    i64 port3 = SYS0(TWEAK_SYS_PORT);
    i64 h2 = spawn_thread();
    Thread *t2 = thread_of_handle(p, h2);
    CHECK(run_as(t2));
    SYS3(TWEAK_SYS_RECV, port3, buf + 2048, 8);
    CHECK(t2->state == PROC_BLOCKED && run_as(t1));
    u64 phys = 0;
    CHECK(arch_user_unmap4k(p->cr3, (u64)(uptr)buf, &phys) == 0);
    pmm_free(phys);
    p->pages--;
    memcpy(buf + 1024, "abcd", 4);
    CHECK(SYS3(TWEAK_SYS_SEND, port3, buf + 1024, 4) == -TWEAK_ERR_FAULT); /* sender's buffer is gone too */
    reset_world("ownership-1");

    /* Legacy WAIT: a sibling closes the child handle while the parent waits. */
    p = start("t-legacy");
    t0 = me();
    buf = ubuf(p, 4096);
    memcpy(buf, "m4-child", 8);
    i64 child = SYS3(TWEAK_SYS_SPAWN, buf, 8, 0);
    CHECK(child > 0);
    HandleEnt ce;
    CHECK(handle_get(&p->handles, child, &ce) == 0 &&
          (ce.flags & (HANDLE_RIGHT_WAIT | HANDLE_RIGHT_QUERY | HANDLE_RIGHT_MANAGE)) ==
              (HANDLE_RIGHT_WAIT | HANDLE_RIGHT_QUERY | HANDLE_RIGHT_MANAGE));
    Process *c = ce.obj;
    h1 = spawn_thread();
    t1 = thread_of_handle(p, h1);
    CHECK(run_as(t0));
    SYS1(TWEAK_SYS_WAIT, child);
    CHECK(t0->state == PROC_BLOCKED && c->obj.refs == 4); /* alive + thread record + handle + waiter */
    CHECK(run_as(t1) && SYS1(TWEAK_SYS_CLOSE, child) == 0);
    CHECK(c->obj.refs == 3 && c->state == PSTATE_LIVE && c->orphaned);
    /* The child dies; the waiter still receives its status. */
    Thread *ct = 0;
    for (int i = 0; i < THREAD_CAP; i++)
        if (thread_slot(i)->proc == c) ct = thread_slot(i);
    CHECK(run_as(ct));
    sys_gone(TWEAK_SYS_EXIT, 42);
    CHECK(t0->state == PROC_READY && t0->frame->rax == 42 && proc_records_live() == 1);
    reset_world("ownership-2");
}

/* ----------------------------------------------- handle duplication */

static void test_dup(void) {
    Process *p = start("t-dup");
    Process *q = proc_create("t-dup2", user_m4_child_elf, user_m4_child_elf_len, 1, -1);
    i64 ev = SYS1(TWEAK_SYS_EVENT_CREATE, 0);
    HandleEnt e;
    handle_get(&p->handles, ev, &e);
    KObject *o = e.obj;
    CHECK(sys6(TWEAK_SYS_HANDLE_DUP, (u64)ev, 0, 0, 0, 0, 0) == -TWEAK_ERR_PERM);
    CHECK(sys6(TWEAK_SYS_HANDLE_DUP, (u64)ev, HANDLE_RIGHT_EXEC, 0, 0, 0, 0) == -TWEAK_ERR_PERM);
    CHECK(sys6(TWEAK_SYS_HANDLE_DUP, (u64)ev, 0x100000000ULL | HANDLE_RIGHT_WAIT, 0, 0, 0, 0) == -TWEAK_ERR_PERM);
    CHECK(sys6(TWEAK_SYS_HANDLE_DUP, 0x7FFFFFFFFFFFFFFFULL, 1, 0, 0, 0, 0) == -TWEAK_ERR_BADH);
    CHECK(o->refs == 1);
    i64 d = sys6(TWEAK_SYS_HANDLE_DUP, (u64)ev, HANDLE_RIGHT_WAIT | HANDLE_RIGHT_QUERY, 0, 0, 0, 0);
    CHECK(d > 0 && o->refs == 2 && SYS1(TWEAK_SYS_HANDLE_INFO, d) == ((i64)HANDLE_EVENT << 32 | 0x110));
    CHECK(sys6(TWEAK_SYS_HANDLE_DUP, (u64)d, HANDLE_RIGHT_SIGNAL, 0, 0, 0, 0) == -TWEAK_ERR_PERM);
    /* Cross-process duplication needs MANAGE on the target process. */
    CHECK(kobj_ref(&q->obj) == 0);
    i64 qh = handle_install(&p->handles, HANDLE_PROC, (u64)proc_index(q), q->pid, &q->obj,
                            HANDLE_RIGHT_WAIT | HANDLE_RIGHT_MANAGE);
    i64 qweak = sys6(TWEAK_SYS_HANDLE_DUP, (u64)qh, HANDLE_RIGHT_WAIT, 0, 0, 0, 0);
    CHECK(qh > 0 && qweak > 0 && q->obj.refs == 4); /* alive + thread + 2 handles */
    CHECK(sys6(TWEAK_SYS_HANDLE_DUP, (u64)ev, HANDLE_RIGHT_WAIT, (u64)qweak, 0, 0, 0) == -TWEAK_ERR_PERM);
    CHECK(sys6(TWEAK_SYS_HANDLE_DUP, (u64)ev, HANDLE_RIGHT_WAIT, (u64)ev, 0, 0, 0) == -TWEAK_ERR_BADH);
    i64 in_q = sys6(TWEAK_SYS_HANDLE_DUP, (u64)ev, HANDLE_RIGHT_WAIT, (u64)qh, 0, 0, 0);
    HandleEnt qe;
    CHECK(in_q > 0 && handle_get(&q->handles, in_q, &qe) == 0 && qe.obj == o && qe.flags == HANDLE_RIGHT_WAIT);
    CHECK(o->refs == 3);
    /* HANDLE_DUP_FROM: a copy here of a handle q holds, with MANAGE on q;
     * q keeps its own. Rights are never widened. */
    CHECK(sys6(TWEAK_SYS_HANDLE_DUP_FROM, (u64)qweak, (u64)in_q, HANDLE_RIGHT_WAIT, 0, 0, 0) == -TWEAK_ERR_PERM);
    CHECK(sys6(TWEAK_SYS_HANDLE_DUP_FROM, (u64)qh, 0x7FFFFFFFULL, HANDLE_RIGHT_WAIT, 0, 0, 0) == -TWEAK_ERR_BADH);
    CHECK(sys6(TWEAK_SYS_HANDLE_DUP_FROM, (u64)qh, (u64)in_q, HANDLE_RIGHT_SIGNAL, 0, 0, 0) == -TWEAK_ERR_PERM);
    i64 back = sys6(TWEAK_SYS_HANDLE_DUP_FROM, (u64)qh, (u64)in_q, HANDLE_RIGHT_WAIT, 0, 0, 0);
    HandleEnt be;
    CHECK(back > 0 && handle_get(&p->handles, back, &be) == 0 && be.obj == o && be.flags == HANDLE_RIGHT_WAIT);
    CHECK(o->refs == 4 && handle_get(&q->handles, in_q, &qe) == 0);
    CHECK(SYS1(TWEAK_SYS_CLOSE, back) == 0 && o->refs == 3);
    i64 same = sys6(TWEAK_SYS_HANDLE_DUP_FROM, (u64)qh, (u64)in_q, 0, 0, 0, 0);
    CHECK(same > 0 && handle_get(&p->handles, same, &be) == 0 && be.flags == HANDLE_RIGHT_WAIT);
    CHECK(SYS1(TWEAK_SYS_CLOSE, same) == 0 && o->refs == 3);
    /* Target table full: NOMEM, no reference leaked, nothing installed. */
    int filled = 0;
    while (handle_free_slots(&q->handles) > 0) {
        CHECK(sys6(TWEAK_SYS_HANDLE_DUP, (u64)ev, HANDLE_RIGHT_WAIT, (u64)qh, 0, 0, 0) > 0);
        filled++;
    }
    CHECK(filled > 0);
    u32 refs = o->refs;
    CHECK(sys6(TWEAK_SYS_HANDLE_DUP, (u64)ev, HANDLE_RIGHT_WAIT, (u64)qh, 0, 0, 0) == -TWEAK_ERR_NOMEM &&
          o->refs == refs);
    /* Map records are not duplicable; ports keep the M3 DUP_PORT contract. */
    i64 map = SYS1(TWEAK_SYS_MAP, 4096);
    CHECK(sys6(TWEAK_SYS_HANDLE_DUP, (u64)map, HANDLE_RIGHT_READ, 0, 0, 0, 0) == -TWEAK_ERR_BADH);
    CHECK(sys6(TWEAK_SYS_DUP_PORT, (u64)ev, HANDLE_RIGHT_WAIT, 0, 0, 0, 0) == -TWEAK_ERR_BADH);
    i64 port = SYS0(TWEAK_SYS_PORT);
    i64 pd = sys6(TWEAK_SYS_HANDLE_DUP, (u64)port, HANDLE_RIGHT_SEND, 0, 0, 0, 0);
    CHECK(pd > 0 && SYS3(TWEAK_SYS_RECV, pd, 0, 1) == -TWEAK_ERR_PERM);
    /* A dead target is rejected. */
    process_kill(q, 1, TWEAK_EXIT_KILLED, 0);
    CHECK(o->refs == 2 && sys6(TWEAK_SYS_HANDLE_DUP, (u64)ev, HANDLE_RIGHT_WAIT, (u64)qh, 0, 0, 0) == -TWEAK_ERR_STATE);
    CHECK(SYS1(TWEAK_SYS_CLOSE, qh) == 0 && SYS1(TWEAK_SYS_CLOSE, qweak) == 0 && proc_records_live() == 1);
    /* PROCESS_TERMINATE requires MANAGE and a live target. */
    reset_world("dup");
}

/* ----------------------------------------------------------------- VM */

static void test_vm(void) {
    Process *p = start("t-vm");
    u8 *buf = ubuf(p, 4096);
    TweakVmInfo *q = (TweakVmInfo *)buf;
    const u64 F = 0x30000000ULL;
    u32 pages0 = p->pages;
    CHECK(SYS3(TWEAK_SYS_VM_RESERVE, F + 1, 4096, RW) == -TWEAK_ERR_INVAL);
    CHECK(SYS3(TWEAK_SYS_VM_RESERVE, F, 0, RW) == -TWEAK_ERR_INVAL);
    CHECK(SYS3(TWEAK_SYS_VM_RESERVE, F, 0xFFFFFFFFFFFFF000ULL, RW) == -TWEAK_ERR_INVAL);
    CHECK(SYS3(TWEAK_SYS_VM_RESERVE, 0, (64ULL << 30) + 1, RW) == -TWEAK_ERR_INVAL);
    CHECK(SYS3(TWEAK_SYS_VM_RESERVE, 0x7FFFFFFFE000ULL, 0x2000, RW) == -TWEAK_ERR_INVAL);
    CHECK(SYS3(TWEAK_SYS_VM_RESERVE, 0xF000, 0x1000, RW) == -TWEAK_ERR_INVAL);
    CHECK(SYS3(TWEAK_SYS_VM_RESERVE, F, 4096, 0x100000003ULL) == -TWEAK_ERR_INVAL);
    CHECK(sys6(TWEAK_SYS_VM_RESERVE, F, 4096, RW, 0x100000001ULL, 0, 0) == -TWEAK_ERR_INVAL);
    CHECK(sys6(TWEAK_SYS_VM_RESERVE, F, 32ULL << 20, RW, TWEAK_VM_COMMIT, 0, 0) == -TWEAK_ERR_INVAL);
    CHECK(SYS3(TWEAK_SYS_VM_RESERVE, 0xBFF000, 0x2000, RW) == -TWEAK_ERR_STATE);
    CHECK(SYS3(TWEAK_SYS_VM_RESERVE, F, 3 * 4096 - 5, RW) == (i64)F); /* size rounds up */
    CHECK(sim_live > 0 && p->pages == pages0); /* reservation allocates nothing */
    CHECK(SYS3(TWEAK_SYS_VM_QUERY, F + 5, q, sizeof(*q)) == 0 && q->base == F && q->size == 3 * 4096 &&
          q->state == TWEAK_VM_STATE_RESERVED && q->region_size == 3 * 4096);
    CHECK(SYS3(TWEAK_SYS_VM_QUERY, F, buf + 4090, sizeof(*q)) == -TWEAK_ERR_FAULT);
    CHECK(SYS3(TWEAK_SYS_VM_QUERY, F + 3 * 4096, q, sizeof(*q)) == 0 && q->state == TWEAK_VM_STATE_FREE &&
          q->region_base == F + 3 * 4096);
    long frames = sim_live;
    CHECK(SYS3(TWEAK_SYS_VM_COMMIT, F, 2 * 4096, RW) == 0 && sim_live >= frames + 2);
    u8 *pg = upage(p, F);
    CHECK(pg && pg[0] == 0 && pg[4095] == 0); /* zero-filled despite stale simulated RAM */
    pg[0] = 0x5A;
    CHECK(SYS3(TWEAK_SYS_VM_COMMIT, F, 3 * 4096, TWEAK_PROT_NONE) == 0 && upage(p, F)[0] == 0x5A);
    CHECK(SYS3(TWEAK_SYS_VM_QUERY, F, q, sizeof(*q)) == 0 && q->size == 2 * 4096 && q->prot == RW);
    CHECK(SYS3(TWEAK_SYS_VM_QUERY, F + 2 * 4096, q, sizeof(*q)) == 0 && q->prot == TWEAK_PROT_NONE &&
          q->state == TWEAK_VM_STATE_COMMITTED);
    /* Inaccessible pages reject kernel copies. */
    CHECK(SYS2(TWEAK_SYS_DEBUG, F + 2 * 4096, 1) == -TWEAK_ERR_FAULT);
    CHECK(SYS3(TWEAK_SYS_VM_PROTECT, F, 3 * 4096, RX) == RW);
    CHECK(SYS3(TWEAK_SYS_VM_QUERY, F, q, sizeof(*q)) == 0 && q->size == 3 * 4096 && q->prot == RX);
    CHECK(SYS3(TWEAK_SYS_VM_PROTECT, F, 3 * 4096, 7) == -TWEAK_ERR_INVAL);
    CHECK(SYS3(TWEAK_SYS_VM_PROTECT, F + 4096, 4096, TWEAK_PROT_NONE) == RX);
    CHECK(SYS2(TWEAK_SYS_VM_DECOMMIT, F + 4096, 4096) == 0);
    /* Protection is all-or-nothing: a hole fails without touching the rest. */
    CHECK(SYS3(TWEAK_SYS_VM_PROTECT, F, 3 * 4096, RW) == -TWEAK_ERR_FAULT);
    CHECK(SYS3(TWEAK_SYS_VM_QUERY, F, q, sizeof(*q)) == 0 && q->prot == RX && q->size == 4096);
    /* Commit rollback under memory pressure leaves the old state exactly. */
    u32 pages_before = p->pages;
    frames = sim_live;
    sim_budget = 0;
    CHECK(SYS3(TWEAK_SYS_VM_COMMIT, F, 3 * 4096, RW) == -TWEAK_ERR_NOMEM);
    sim_budget = -1;
    CHECK(p->pages == pages_before && sim_live == frames && upage(p, F + 4096) == 0);
    CHECK(SYS3(TWEAK_SYS_VM_RESERVE, 0, 8 * 4096, RW) == 0x10000000LL);
    sim_budget = 5;
    i64 big = sys6(TWEAK_SYS_VM_RESERVE, 0, 64 * 4096, RW, TWEAK_VM_COMMIT, 0, 0);
    sim_budget = -1;
    CHECK(big == -TWEAK_ERR_NOMEM && p->pages <= pages_before + 5 && upage(p, 0x10000000ULL + 8 * 4096) == 0);
    CHECK(SYS3(TWEAK_SYS_VM_QUERY, 0x10000000ULL + 8 * 4096, q, sizeof(*q)) == 0 && q->state == TWEAK_VM_STATE_FREE);
    /* Release of a huge sparse reservation is fast and exact. */
    i64 huge = SYS3(TWEAK_SYS_VM_RESERVE, 0, 32ULL << 30, RW);
    CHECK(huge > 0 && SYS3(TWEAK_SYS_VM_COMMIT, (u64)huge + (17ULL << 30), 4096, RW) == 0);
    CHECK(SYS3(TWEAK_SYS_VM_QUERY, (u64)huge, q, sizeof(*q)) == 0 && q->size == (17ULL << 30));
    /* Demand zero: the page has its own frame once written. */
    CHECK(arch_user_zcow_break(p->cr3, (u64)huge + (17ULL << 30), &p->pages) == 1);
    frames = sim_live;
    CHECK(SYS1(TWEAK_SYS_VM_RELEASE, (u64)huge) == 0 && sim_live == frames - 1);
    CHECK(SYS2(TWEAK_SYS_VM_DECOMMIT, F, 0) == -TWEAK_ERR_INVAL && SYS2(TWEAK_SYS_VM_DECOMMIT, F + 1, 4096) == -TWEAK_ERR_INVAL);
    CHECK(SYS2(TWEAK_SYS_VM_DECOMMIT, 0xA00000, 4096) == -TWEAK_ERR_INVAL); /* legacy fixed window */
    CHECK(SYS3(TWEAK_SYS_VM_COMMIT, 0x400000, 4096, RW) == -TWEAK_ERR_INVAL);   /* image window */
    CHECK(SYS3(TWEAK_SYS_VM_COMMIT, 0x5000000000ULL, 4096, RW) == -TWEAK_ERR_FAULT); /* not reserved */
    CHECK(SYS1(TWEAK_SYS_VM_RELEASE, F + 4096) == -TWEAK_ERR_FAULT && SYS1(TWEAK_SYS_VM_RELEASE, 0x400000) == -TWEAK_ERR_INVAL);
    CHECK(SYS1(TWEAK_SYS_VM_RELEASE, F) == 0 && SYS1(TWEAK_SYS_VM_RELEASE, 0x10000000ULL) == 0);
    reset_world("vm");
}

/* ------------------------------------------------------------ sections */

static void test_sections(void) {
    Process *p = start("t-sec");
    Process *q = proc_create("t-sec2", user_m4_child_elf, user_m4_child_elf_len, 1, -1);
    CHECK(SYS2(TWEAK_SYS_SECTION_CREATE, 0, 0) == -TWEAK_ERR_INVAL);
    CHECK(SYS2(TWEAK_SYS_SECTION_CREATE, 4096, 2) == -TWEAK_ERR_INVAL); /* bit 0 is IMAGE since M5 */
    CHECK(SYS2(TWEAK_SYS_SECTION_CREATE, (4ULL << 20) + 1, 0) == -TWEAK_ERR_INVAL);
    long frames = sim_live;
    sim_budget = 1;
    CHECK(SYS2(TWEAK_SYS_SECTION_CREATE, 3 * 4096, 0) == -TWEAK_ERR_NOMEM);
    sim_budget = -1;
    CHECK(sim_live == frames && section_live_count() == 0);
    i64 s = SYS2(TWEAK_SYS_SECTION_CREATE, 2 * 4096, 0);
    CHECK(s > 0 && section_live_pages() == 2 && sim_live == frames + 2);
    HandleEnt e;
    handle_get(&p->handles, s, &e);
    Section *sec = e.obj;
    i64 v1 = sys6(TWEAK_SYS_SECTION_MAP, (u64)s, 0, RW, 0, 0, 0);
    CHECK(v1 > 0);
    u8 *a = upage(p, (u64)v1);
    CHECK(a && a[0] == 0);
    a[0] = 0x77;
    /* Same frames in another process through a duplicated handle. */
    CHECK(kobj_ref(&q->obj) == 0);
    i64 qh = handle_install(&p->handles, HANDLE_PROC, (u64)proc_index(q), q->pid, &q->obj, HANDLE_RIGHT_MANAGE);
    i64 in_q = sys6(TWEAK_SYS_HANDLE_DUP, (u64)s, HANDLE_RIGHT_READ, (u64)qh, 0, 0, 0);
    CHECK(in_q > 0 && sec->obj.refs == 3);
    u64 qview = 0;
    CHECK(vm_map_section(&q->vm, sec, 0, TWEAK_PROT_READ, 4096, 0, &qview) == 0);
    u64 leaf_p = 0, leaf_q = 0;
    CHECK(arch_user_probe(p->cr3, (u64)v1 + 4096, &leaf_p, 0) == 0 && arch_user_probe(q->cr3, qview, &leaf_q, 0) == 0);
    CHECK((leaf_p & 0x000FFFFFFFFFF000ULL) == (leaf_q & 0x000FFFFFFFFFF000ULL));
    CHECK((leaf_q & TWEAK_VMM_WRITE) == 0 && (leaf_q & TWEAK_VMM_NX) && (leaf_p & TWEAK_VMM_WRITE));
    CHECK(sec->writable_views == 1 && sec->exec_views == 0);
    /* W^X across views and processes. */
    CHECK(sys6(TWEAK_SYS_SECTION_MAP, (u64)s, 0, RX, 0, 0, 0) == -TWEAK_ERR_STATE);
    CHECK(sys6(TWEAK_SYS_SECTION_MAP, (u64)s, 0, 7, 0, 0, 0) == -TWEAK_ERR_INVAL);
    CHECK(sys6(TWEAK_SYS_SECTION_MAP, (u64)s, 0, 8, 0, 0, 0) == -TWEAK_ERR_INVAL);
    CHECK(sys6(TWEAK_SYS_SECTION_MAP, (u64)s, 0, RW, 4096, 8192, 0) == -TWEAK_ERR_INVAL);
    CHECK(sys6(TWEAK_SYS_SECTION_MAP, (u64)s, 0, RW, 4095, 0, 0) == -TWEAK_ERR_INVAL);
    CHECK(sys6(TWEAK_SYS_SECTION_MAP, (u64)s, 0, RW, 0xFFFFFFFFFFFFF000ULL, 0, 0) == -TWEAK_ERR_INVAL);
    CHECK(sys6(TWEAK_SYS_SECTION_MAP, (u64)s, (u64)v1, RW, 0, 0, 0) == -TWEAK_ERR_STATE);
    i64 rdonly = sys6(TWEAK_SYS_HANDLE_DUP, (u64)s, HANDLE_RIGHT_READ, 0, 0, 0, 0);
    CHECK(sys6(TWEAK_SYS_SECTION_MAP, (u64)rdonly, 0, RW, 0, 0, 0) == -TWEAK_ERR_PERM);
    /* Map failure unwinds: table OOM midway leaves no view and no extra ref. */
    u32 refs = sec->obj.refs, regions = p->vm.count;
    sim_budget = 0;
    i64 bad = sys6(TWEAK_SYS_SECTION_MAP, (u64)s, 0x7000000000ULL, TWEAK_PROT_READ, 0, 0, 0);
    sim_budget = -1;
    CHECK(bad == -TWEAK_ERR_NOMEM && sec->obj.refs == refs && p->vm.count == regions);
    CHECK(sec->writable_views == 1);
    /* Teardown of a process with a view unmaps without freeing section frames. */
    process_kill(q, 0, TWEAK_EXIT_KILLED, 0);
    CHECK(sec->obj.refs == 3 && sim_frame_used(leaf_q & 0x000FFFFFFFFFF000ULL)); /* s, rdonly, view */
    CHECK(SYS1(TWEAK_SYS_CLOSE, s) == 0 && SYS1(TWEAK_SYS_CLOSE, rdonly) == 0 && section_live_count() == 1);
    CHECK(SYS1(TWEAK_SYS_SECTION_UNMAP, (u64)v1 + 4096) == -TWEAK_ERR_FAULT);
    CHECK(SYS1(TWEAK_SYS_VM_RELEASE, (u64)v1) == -TWEAK_ERR_INVAL);
    frames = sim_live;
    CHECK(SYS1(TWEAK_SYS_SECTION_UNMAP, (u64)v1) == 0 && section_live_count() == 0 && sim_live == frames - 2);
    CHECK(SYS1(TWEAK_SYS_SECTION_UNMAP, (u64)v1) == -TWEAK_ERR_FAULT);
    /* Process exit with a live view and an open handle releases everything. */
    s = SYS2(TWEAK_SYS_SECTION_CREATE, 4096, 0);
    CHECK(sys6(TWEAK_SYS_SECTION_MAP, (u64)s, 0, RX, 0, 0, 0) > 0);
    reset_world("sections");
}

/* ---------------------------------------------------------- exceptions */

static void test_exceptions(void) {
    Process *p = start("t-exc");
    Thread *t = me();
    u8 *stack = ubuf(p, 4 * 4096);
    u64 top = (u64)(uptr)stack + 4 * 4096;
    CHECK(SYS1(TWEAK_SYS_EXC_HANDLER, TWEAK_USER_LIMIT) == -TWEAK_ERR_INVAL);
    CHECK(SYS2(TWEAK_SYS_EXC_RETURN, stack, TWEAK_EXC_CONTINUE) == -TWEAK_ERR_STATE);
    CHECK(SYS1(TWEAK_SYS_EXC_HANDLER, 0x401000) == 0 && SYS1(TWEAK_SYS_EXC_HANDLER, 0x401000) == 0x401000);
    /* A #PF in ring 3 is delivered on the thread's own stack. */
    InterruptFrame *f = t->frame;
    f->vector = 14;
    f->err = 6;
    f->rip = 0x400123;
    f->rsp = top - 64;
    f->rbx = 0xB0B;
    f->rflags = 0x202 | (1ULL << 8);
    sim_cr2 = 0x123456789ULL;
    CHECK(process_resume_frame(f) == f && me() == t && t->in_exception);
    u64 recp = f->rdi;
    TweakExceptionRecord *r = (TweakExceptionRecord *)(uptr)recp;
    CHECK(f->rip == 0x401000 && f->rsp == recp - 8 && (recp & 15) == 0 && recp + sizeof(*r) <= top - 64 - 128);
    CHECK(f->rflags == 0x202 && f->cs == TWEAK_USER_CS && *(u64 *)(uptr)(recp - 8) == 0);
    CHECK(r->size == 192 && r->version == 1 && r->vector == 14 && r->error_code == 6 &&
          r->fault_address == 0x123456789ULL && r->rip == 0x400123 && r->rbx == 0xB0B && r->rsp == top - 64);
    /* Malformed resumes are refused; the thread stays in its handler. */
    r->rip = TWEAK_KERNEL_VMA;
    CHECK(SYS2(TWEAK_SYS_EXC_RETURN, recp, TWEAK_EXC_CONTINUE) == -TWEAK_ERR_INVAL && t->in_exception);
    r->rip = 0x400200;
    r->rsp = 0x800000000000ULL;
    CHECK(SYS2(TWEAK_SYS_EXC_RETURN, recp, TWEAK_EXC_CONTINUE) == -TWEAK_ERR_INVAL);
    r->rsp = top - 64;
    r->version = 2;
    CHECK(SYS2(TWEAK_SYS_EXC_RETURN, recp, TWEAK_EXC_CONTINUE) == -TWEAK_ERR_INVAL);
    r->version = 1;
    CHECK(SYS2(TWEAK_SYS_EXC_RETURN, recp, 5) == -TWEAK_ERR_INVAL);
    CHECK(SYS2(TWEAK_SYS_EXC_RETURN, TWEAK_KERNEL_VMA, TWEAK_EXC_CONTINUE) == -TWEAK_ERR_FAULT);
    /* A valid resume restores every register and forces IRETQ once. */
    r->rflags = ~0ULL;
    r->rcx = 0xC0C;
    r->r11 = 0x1111;
    r->rax = 0xAAAA;
    f = t->frame;
    f->rax = TWEAK_SYS_EXC_RETURN;
    f->rdi = recp;
    f->rsi = TWEAK_EXC_CONTINUE;
    syscall_dispatch(f);
    CHECK(!t->in_exception && f->rip == 0x400200 && f->rsp == top - 64 && f->rax == 0xAAAA && f->rcx == 0xC0C &&
          f->r11 == 0x1111 && f->rbx == 0xB0B);
    CHECK(f->rflags == (0x240DD5ULL | 0x202) && f->cs == TWEAK_USER_CS && f->ss == TWEAK_USER_SS);
    CHECK(syscall_sysret_ok(0x400200, 0x202, TWEAK_USER_CS) == 0 && syscall_sysret_ok(0x400200, 0x202, TWEAK_USER_CS) == 1);
    /* An unwritable stack cannot receive a record: the process dies. */
    i64 h1 = spawn_thread();
    Thread *t1 = thread_of_handle(p, h1);
    CHECK(kobj_ref(&p->obj) == 0 && kobj_ref(&t1->obj) == 0); /* inspect records after death */
    f = t->frame;
    f->vector = 6;
    f->rsp = TWEAK_USER_MAP_BASE + 4096; /* not mapped */
    EXPECT_HALT(process_resume_frame(f));
    CHECK(p->state == PSTATE_DEAD && p->exit_reason == TWEAK_EXIT_FAULT && p->exit_detail == 6 &&
          t1->state == PROC_DEAD && t1->exit_reason == TWEAK_EXIT_KILLED && t1->exit_status == -1);
    kobj_unref(&t1->obj);
    kobj_unref(&p->obj);
    reset_world("exceptions-1");

    /* Nested fault while handling one terminates instead of recursing. */
    p = start("t-exc2");
    kobj_ref(&p->obj);
    t = me();
    stack = ubuf(p, 4096);
    CHECK(SYS1(TWEAK_SYS_EXC_HANDLER, 0x401000) == 0);
    f = t->frame;
    f->vector = 13;
    f->rsp = (u64)(uptr)stack + 4096;
    CHECK(process_resume_frame(f) == f && t->in_exception);
    f->vector = 14;
    EXPECT_HALT(process_resume_frame(f));
    CHECK(p->state == PSTATE_DEAD && p->exit_reason == TWEAK_EXIT_FAULT && p->exit_status == -1);
    kobj_unref(&p->obj);
    reset_world("exceptions-2");

    /* TERMINATE action from the handler. */
    p = start("t-exc3");
    kobj_ref(&p->obj);
    t = me();
    stack = ubuf(p, 4096);
    SYS1(TWEAK_SYS_EXC_HANDLER, 0x401000);
    f = t->frame;
    f->vector = 3;
    f->rsp = (u64)(uptr)stack + 4096;
    CHECK(process_resume_frame(f) == f && t->in_exception);
    EXPECT_HALT(exc_return_terminate(f->rdi));
    CHECK(p->state == PSTATE_DEAD && p->exit_reason == TWEAK_EXIT_FAULT && p->exit_status == -1);
    kobj_unref(&p->obj);
    reset_world("exceptions-3");
}

/* ------------------------------------------------- process termination */

static void test_terminate(void) {
    Process *p = start("t-term");
    Process *q = proc_create("t-victim", user_m4_child_elf, user_m4_child_elf_len, 1, -1);
    CHECK(kobj_ref(&q->obj) == 0 && kobj_ref(&q->obj) == 0);
    i64 strong = handle_install(&p->handles, HANDLE_PROC, (u64)proc_index(q), q->pid, &q->obj,
                                HANDLE_RIGHT_MANAGE | HANDLE_RIGHT_WAIT | HANDLE_RIGHT_QUERY);
    i64 weak = handle_install(&p->handles, HANDLE_PROC, (u64)proc_index(q), q->pid, &q->obj, HANDLE_RIGHT_WAIT);
    CHECK(SYS2(TWEAK_SYS_PROCESS_TERMINATE, weak, 1) == -TWEAK_ERR_PERM);
    CHECK(SYS2(TWEAK_SYS_PROCESS_TERMINATE, 0, 1) == -TWEAK_ERR_BADH);
    /* Give the victim a blocked thread and a sleeping one. */
    Thread *q0 = 0;
    for (int i = 0; i < THREAD_CAP; i++)
        if (thread_slot(i)->proc == q) q0 = thread_slot(i);
    CHECK(run_as(q0));
    i64 qe = SYS1(TWEAK_SYS_EVENT_CREATE, 0);
    i64 qt = spawn_thread();
    Thread *q1 = thread_of_handle(q, qt);
    SYS2(TWEAK_SYS_WAIT_ONE, qe, INF);
    CHECK(run_as(q1));
    SYS1(TWEAK_SYS_SLEEP, 500);
    Thread *p0 = me();
    CHECK(p0->proc == p);
    CHECK(SYS2(TWEAK_SYS_PROCESS_TERMINATE, strong, 0x1FFFFFFFFULL) == 0);
    CHECK(q->state == PSTATE_DEAD && q->exit_reason == TWEAK_EXIT_KILLED && q->exit_status == -1);
    CHECK(q0->state == PROC_UNUSED && q1->state == PROC_UNUSED && sync_live_events() == 0);
    CHECK(SYS2(TWEAK_SYS_PROCESS_TERMINATE, strong, 1) == -TWEAK_ERR_STATE);
    CHECK(SYS2(TWEAK_SYS_WAIT_ONE, weak, 0) == 0 && SYS1(TWEAK_SYS_WAIT, strong) == -1);
    CHECK(SYS1(TWEAK_SYS_CLOSE, weak) == 0 && proc_records_live() == 1);
    /* Self-termination through a handle to oneself. */
    CHECK(kobj_ref(&p->obj) == 0 && kobj_ref(&p->obj) == 0);
    i64 self = handle_install(&p->handles, HANDLE_PROC, (u64)proc_index(p), p->pid, &p->obj, HANDLE_RIGHT_MANAGE);
    EXPECT_HALT(sys_gone(TWEAK_SYS_PROCESS_TERMINATE, (u64)self));
    CHECK(p->state == PSTATE_DEAD && p->exit_reason == TWEAK_EXIT_KILLED && p->obj.refs == 1);
    kobj_unref(&p->obj);
    reset_world("terminate");
}

/* ------------------------------------------------------------- misc ABI */


/* -------------------------------------------- adversarial review (M4 RC) */

static KObject *obj_of(Process *p, i64 h) {
    HandleEnt e;
    if (handle_get(&p->handles, h, &e)) return 0;
    return e.type == HANDLE_PORT ? port_object((int)e.base - 1) : (KObject *)e.obj;
}

/* A thread that finishes a wait runs right after the current slice ends,
 * ahead of threads that are only busy; it then rejoins the rotation. */
static void test_wake_boost(void) {
    Process *p = start("boost");
    Thread *t0 = me();
    Thread *a = thread_of_handle(p, spawn_thread());
    Thread *b = thread_of_handle(p, spawn_thread());
    Thread *c = thread_of_handle(p, spawn_thread());
    CHECK(a->boost == 0 && b->boost == 0 && c->boost == 0);
    i64 ev = SYS1(TWEAK_SYS_EVENT_CREATE, 0);
    CHECK(run_as(c));
    SYS2(TWEAK_SYS_WAIT_ONE, ev, INF);
    CHECK(c->state == PROC_BLOCKED);
    CHECK(run_as(t0) && SYS1(TWEAK_SYS_EVENT_SET, ev) == 0 && c->state == PROC_READY && c->boost == 1);
    tick();
    CHECK(me() == c && t0->boost == 0);
    tick();
    CHECK(c->boost == 0 && me() != c);
    /* c used a whole slice: its next wake brings no boost. */
    CHECK(c->hog == 1);
    CHECK(run_as(c));
    SYS2(TWEAK_SYS_WAIT_ONE, ev, INF);
    CHECK(run_as(t0) && SYS1(TWEAK_SYS_EVENT_SET, ev) == 0 && c->state == PROC_READY && c->boost == 0 && c->hog == 0);
    /* A short burst (blocked before the timer) earns it back. */
    CHECK(run_as(c));
    SYS2(TWEAK_SYS_WAIT_ONE, ev, INF);
    CHECK(run_as(t0) && SYS1(TWEAK_SYS_EVENT_SET, ev) == 0 && c->boost == 1);
    CHECK(run_as(t0));
    /* Without a woken thread the timer keeps plain rotation. */
    Thread *before = me();
    tick();
    CHECK(me() != before);
    CHECK(run_as(t0));
}

static void test_review_waits(void) {
    Process *p = start("r-wait");
    Thread *t0 = me();
    u8 *buf = ubuf(p, 4096);
    /* Signal and timeout due on the same tick: exactly one completion, the
     * signal wins because it is processed first, the event is consumed once. */
    i64 ev = SYS1(TWEAK_SYS_EVENT_CREATE, 0);
    i64 h1 = spawn_thread();
    Thread *t1 = thread_of_handle(p, h1);
    CHECK(run_as(t1));
    SYS2(TWEAK_SYS_WAIT_ONE, ev, 2);
    CHECK(t1->state == PROC_BLOCKED && me() == t0);
    sim_ticks += 10; /* timeout is overdue but no tick has been processed */
    CHECK(SYS1(TWEAK_SYS_EVENT_SET, ev) == 0);
    CHECK(t1->state == PROC_READY && t1->frame->rax == 0 && SYS2(TWEAK_SYS_WAIT_ONE, ev, 0) == TWEAK_WAIT_TIMEOUT);
    KObject *evo = obj_of(p, ev);
    CHECK(evo->refs == 1 && evo->wait_head == 0);
    tick();
    CHECK(t1->frame->rax == 0); /* a late timeout scan never rewrites a finished wait */
    /* Partial semaphore release: FIFO, exactly `count` waiters, no residue. */
    i64 sem = SYS2(TWEAK_SYS_SEM_CREATE, 0, 10);
    i64 hw[3];
    Thread *w[3];
    for (int i = 0; i < 3; i++) {
        hw[i] = spawn_thread();
        w[i] = thread_of_handle(p, hw[i]);
        CHECK(run_as(w[i]));
        SYS2(TWEAK_SYS_WAIT_ONE, sem, INF);
    }
    CHECK(run_as(t0) && SYS2(TWEAK_SYS_SEM_RELEASE, sem, 2) == 0);
    CHECK(w[0]->state == PROC_READY && w[1]->state == PROC_READY && w[2]->state == PROC_BLOCKED);
    CHECK(((KSemaphore *)obj_of(p, sem))->count == 0);
    CHECK(SYS2(TWEAK_SYS_SEM_RELEASE, sem, 3) == 0 && w[2]->state == PROC_READY &&
          ((KSemaphore *)obj_of(p, sem))->count == 2);
    /* WAIT_ANY on the same object eight times, then killed: all refs return. */
    i64 *ids = (i64 *)buf;
    i64 ev2 = SYS1(TWEAK_SYS_EVENT_CREATE, 0);
    for (int i = 0; i < 8; i++) ids[i] = ev2;
    CHECK(run_as(t1));
    SYS3(TWEAK_SYS_WAIT_ANY, ids, 8, INF);
    KObject *e2 = obj_of(p, ev2);
    CHECK(t1->state == PROC_BLOCKED && e2->refs == 9);
    CHECK(SYS1(TWEAK_SYS_EVENT_SET, ev2) == 0 && t1->state == PROC_READY && t1->frame->rax == 0 && e2->refs == 1 &&
          e2->wait_head == 0 && ((KEvent *)e2)->state == 0);
    /* Mixed WAIT_ANY across types; the waited thread exits. */
    CHECK(run_as(t1));
    ids[0] = ev2;
    ids[1] = sem;
    ids[2] = hw[0];
    for (int i = 0; i < 2; i++) SYS2(TWEAK_SYS_WAIT_ONE, sem, 0); /* drain */
    SYS3(TWEAK_SYS_WAIT_ANY, ids, 3, INF);
    CHECK(t1->state == PROC_BLOCKED);
    CHECK(run_as(w[0]));
    sys_gone(TWEAK_SYS_THREAD_EXIT, 3);
    CHECK(t1->state == PROC_READY && t1->frame->rax == 2 && e2->refs == 1 && obj_of(p, sem)->refs == 1);
    /* Port: a generic waiter ahead of a receiver is woken without consuming;
     * the receiver then gets the message. */
    i64 port = SYS0(TWEAK_SYS_PORT);
    CHECK(run_as(w[1]));
    SYS2(TWEAK_SYS_WAIT_ONE, port, INF);
    CHECK(run_as(w[2]));
    SYS3(TWEAK_SYS_RECV, port, buf + 512, 64);
    CHECK(w[1]->state == PROC_BLOCKED && w[2]->state == PROC_BLOCKED && run_as(t0));
    memcpy(buf + 1024, "xy", 2);
    CHECK(SYS3(TWEAK_SYS_SEND, port, buf + 1024, 2) == 2);
    CHECK(w[1]->state == PROC_READY && w[1]->frame->rax == 0);
    CHECK(w[2]->state == PROC_READY && w[2]->pending_copy && w[2]->pending_len == 2);
    CHECK(run_as(w[2]) && w[2]->frame->rax == 2 && buf[512] == 'x' && SYS2(TWEAK_SYS_WAIT_ONE, port, 0) == TWEAK_WAIT_TIMEOUT);
    reset_world("review-waits");
}

static void test_review_types(void) {
    Process *p = start("r-type");
    i64 ev = SYS1(TWEAK_SYS_EVENT_CREATE, 0);
    i64 sem = SYS2(TWEAK_SYS_SEM_CREATE, 1, 1);
    i64 sec = SYS2(TWEAK_SYS_SECTION_CREATE, 4096, 0);
    i64 th = spawn_thread();
    i64 port = SYS0(TWEAK_SYS_PORT);
    i64 map = SYS1(TWEAK_SYS_MAP, 4096);
    /* Every new call rejects every wrong handle type with BADH, never PERM. */
    i64 wrong[] = {ev, sem, th, port, map};
    for (unsigned i = 0; i < sizeof(wrong) / sizeof(wrong[0]); i++)
        CHECK(sys6(TWEAK_SYS_SECTION_MAP, (u64)wrong[i], 0, TWEAK_PROT_READ, 0, 0, 0) == -TWEAK_ERR_BADH);
    CHECK(SYS2(TWEAK_SYS_WAIT_ONE, sec, 0) == -TWEAK_ERR_BADH && SYS2(TWEAK_SYS_WAIT_ONE, map, 0) == -TWEAK_ERR_BADH);
    CHECK(SYS3(TWEAK_SYS_EXIT_INFO, ev, 0, 32) == -TWEAK_ERR_BADH && SYS3(TWEAK_SYS_EXIT_INFO, sec, 0, 32) == -TWEAK_ERR_BADH);
    CHECK(SYS2(TWEAK_SYS_PROCESS_TERMINATE, th, 0) == -TWEAK_ERR_BADH);
    CHECK(SYS2(TWEAK_SYS_PROCESS_TERMINATE, ev, 0) == -TWEAK_ERR_BADH);
    CHECK(sys6(TWEAK_SYS_HANDLE_DUP, (u64)ev, HANDLE_RIGHT_WAIT, (u64)th, 0, 0, 0) == -TWEAK_ERR_BADH);
    CHECK(sys6(TWEAK_SYS_HANDLE_DUP, (u64)ev, HANDLE_RIGHT_WAIT, (u64)sec, 0, 0, 0) == -TWEAK_ERR_BADH);
    CHECK(SYS1(TWEAK_SYS_EVENT_SET, th) == -TWEAK_ERR_BADH && SYS2(TWEAK_SYS_SEM_RELEASE, sec, 1) == -TWEAK_ERR_BADH);
    CHECK(SYS1(TWEAK_SYS_HANDLE, ev) == -TWEAK_ERR_BADH && SYS2(TWEAK_SYS_PROTECT, sec, 1) == -TWEAK_ERR_BADH);
    CHECK(SYS1(TWEAK_SYS_UNMAP, sec) == -TWEAK_ERR_BADH && SYS1(TWEAK_SYS_WAIT, th) == -TWEAK_ERR_BADH);
    CHECK(sys6(TWEAK_SYS_SEND, (u64)ev, 0, 1, 0, 0, 0) == -TWEAK_ERR_BADH);
    CHECK(sys6(TWEAK_SYS_DUP_PORT, (u64)sec, 4, 0, 0, 0, 0) == -TWEAK_ERR_BADH);
    /* Rights-before-state: a QUERY-less thread handle cannot read exit info. */
    i64 wonly = sys6(TWEAK_SYS_HANDLE_DUP, (u64)th, HANDLE_RIGHT_WAIT, 0, 0, 0, 0);
    CHECK(SYS3(TWEAK_SYS_EXIT_INFO, wonly, 0, 32) == -TWEAK_ERR_PERM);
    /* Stale ids after close, including through every new call. */
    CHECK(SYS1(TWEAK_SYS_CLOSE, ev) == 0);
    CHECK(SYS1(TWEAK_SYS_EVENT_SET, ev) == -TWEAK_ERR_BADH && SYS2(TWEAK_SYS_WAIT_ONE, ev, 0) == -TWEAK_ERR_BADH);
    CHECK(sys6(TWEAK_SYS_HANDLE_DUP, (u64)ev, HANDLE_RIGHT_WAIT, 0, 0, 0, 0) == -TWEAK_ERR_BADH &&
          SYS1(TWEAK_SYS_HANDLE_INFO, ev) == -TWEAK_ERR_BADH);
    (void)p;
    reset_world("review-types");
}

static void test_review_sections(void) {
    /* Object-level W^X across processes, through teardown of the RX holder. */
    Process *a = start("r-sec-a");
    Thread *ta = me();
    Process *b = proc_create("r-sec-b", user_m4_child_elf, user_m4_child_elf_len, 1, -1);
    Thread *tb = 0;
    for (int i = 0; i < THREAD_CAP; i++)
        if (thread_slot(i)->proc == b) tb = thread_slot(i);
    i64 s = SYS2(TWEAK_SYS_SECTION_CREATE, 8192, 0);
    Section *sec = (Section *)obj_of(a, s);
    CHECK(kobj_ref(&b->obj) == 0);
    i64 bh = handle_install(&a->handles, HANDLE_PROC, (u64)proc_index(b), b->pid, &b->obj, HANDLE_RIGHT_MANAGE);
    i64 in_b = sys6(TWEAK_SYS_HANDLE_DUP, (u64)s, HANDLE_RIGHT_READ | HANDLE_RIGHT_EXEC, (u64)bh, 0, 0, 0);
    CHECK(in_b > 0);
    i64 rw = sys6(TWEAK_SYS_SECTION_MAP, (u64)s, 0, RW, 4096, 0, 0); /* partial view, second page only */
    CHECK(rw > 0 && run_as(tb));
    /* W^X is per object, not per page range: B cannot map even the first page RX. */
    CHECK(sys6(TWEAK_SYS_SECTION_MAP, (u64)in_b, 0, RX, 0, 4096, 0) == -TWEAK_ERR_STATE);
    CHECK(sys6(TWEAK_SYS_SECTION_MAP, (u64)in_b, 0, RW, 0, 0, 0) == -TWEAK_ERR_PERM); /* no WRITE right */
    CHECK(run_as(ta) && SYS1(TWEAK_SYS_SECTION_UNMAP, (u64)rw) == 0 && sec->writable_views == 0);
    CHECK(run_as(tb));
    i64 rx1 = sys6(TWEAK_SYS_SECTION_MAP, (u64)in_b, 0, RX, 0, 0, 0);
    i64 rx2 = sys6(TWEAK_SYS_SECTION_MAP, (u64)in_b, 0, 4, 4096, 0, 0); /* X-only is RX */
    CHECK(rx1 > 0 && rx2 > 0 && sec->exec_views == 2);
    CHECK(run_as(ta) && sys6(TWEAK_SYS_SECTION_MAP, (u64)s, 0, RW, 0, 0, 0) == -TWEAK_ERR_STATE);
    CHECK(sys6(TWEAK_SYS_SECTION_MAP, (u64)s, 0, TWEAK_PROT_READ, 0, 0, 0) > 0); /* RO alongside RX is fine */
    /* B dies with both RX views mapped: counters return to zero, A may write. */
    process_kill(b, 0, TWEAK_EXIT_KILLED, 0);
    CHECK(sec->exec_views == 0 && sec->writable_views == 0 && sec->obj.refs == 2);
    CHECK(sys6(TWEAK_SYS_SECTION_MAP, (u64)s, 0, RW, 0, 0, 0) > 0 && sec->writable_views == 1);
    /* Remap at the exact address that was just unmapped. */
    i64 v = sys6(TWEAK_SYS_SECTION_MAP, (u64)s, 0, TWEAK_PROT_READ, 0, 4096, 0);
    CHECK(v > 0 && SYS1(TWEAK_SYS_SECTION_UNMAP, (u64)v) == 0);
    CHECK(sys6(TWEAK_SYS_SECTION_MAP, (u64)s, (u64)v, TWEAK_PROT_READ, 0, 4096, 0) == v);
    (void)a;
    reset_world("review-sections");
}

static void test_review_vm(void) {
    Process *p = start("r-vm");
    u8 *buf = ubuf(p, 4096);
    TweakVmInfo *q = (TweakVmInfo *)buf;
    const u64 B = 0x40000000ULL;
    long frames0 = sim_live;
    CHECK(SYS3(TWEAK_SYS_VM_RESERVE, B, 16 * 4096, RW) == (i64)B);
    /* Mixed state: committed RW, committed NONE, decommitted, never committed. */
    CHECK(SYS3(TWEAK_SYS_VM_COMMIT, B, 8 * 4096, RW) == 0);
    CHECK(SYS3(TWEAK_SYS_VM_PROTECT, B + 2 * 4096, 2 * 4096, TWEAK_PROT_NONE) == RW);
    CHECK(SYS2(TWEAK_SYS_VM_DECOMMIT, B + 5 * 4096, 2 * 4096) == 0);
    CHECK(SYS3(TWEAK_SYS_VM_COMMIT, B + 12 * 4096, 4096, RX) == 0);
    /* Last page of a protect range missing: nothing changes. */
    CHECK(SYS3(TWEAK_SYS_VM_PROTECT, B, 6 * 4096, TWEAK_PROT_READ) == -TWEAK_ERR_FAULT);
    CHECK(SYS3(TWEAK_SYS_VM_QUERY, B, q, 48) == 0 && q->prot == RW && q->size == 2 * 4096);
    CHECK(SYS3(TWEAK_SYS_VM_QUERY, B + 2 * 4096, q, 48) == 0 && q->prot == TWEAK_PROT_NONE && q->size == 2 * 4096);
    CHECK(SYS3(TWEAK_SYS_VM_QUERY, B + 4 * 4096, q, 48) == 0 && q->prot == RW && q->size == 4096);
    CHECK(SYS3(TWEAK_SYS_VM_QUERY, B + 5 * 4096, q, 48) == 0 && q->state == TWEAK_VM_STATE_RESERVED && q->size == 2 * 4096);
    CHECK(SYS3(TWEAK_SYS_VM_QUERY, B + 8 * 4096, q, 48) == 0 && q->state == TWEAK_VM_STATE_RESERVED && q->size == 4 * 4096);
    /* Size overflow and wrap probes. */
    CHECK(SYS3(TWEAK_SYS_VM_COMMIT, B, 0xFFFFFFFFFFFFF001ULL, RW) == -TWEAK_ERR_INVAL);
    CHECK(SYS2(TWEAK_SYS_VM_DECOMMIT, B, 0xFFFFFFFFFFFFF000ULL) == -TWEAK_ERR_INVAL);
    CHECK(SYS3(TWEAK_SYS_VM_PROTECT, B, 0xFFFFFFFFFFFFF000ULL, RW) == -TWEAK_ERR_INVAL);
    CHECK(SYS3(TWEAK_SYS_VM_RESERVE, 0, 0xFFFFFFFFFFFFF001ULL, RW) == -TWEAK_ERR_INVAL);
    CHECK(sys6(TWEAK_SYS_SECTION_MAP, 0, 0, 1, 0, 0xFFFFFFFFFFFFF001ULL, 0) == -TWEAK_ERR_BADH);
    i64 s = SYS2(TWEAK_SYS_SECTION_CREATE, 4096, 0);
    CHECK(sys6(TWEAK_SYS_SECTION_MAP, (u64)s, 0, 1, 0, 0xFFFFFFFFFFFFF001ULL, 0) == -TWEAK_ERR_INVAL);
    CHECK(sys6(TWEAK_SYS_SECTION_MAP, (u64)s, 0, 1, 0, 0xFFFFFFFFFFFFF000ULL, 0) == -TWEAK_ERR_INVAL);
    CHECK(sys6(TWEAK_SYS_SECTION_MAP, (u64)s, 0x7FFFFFFFF000ULL, 1, 0, 0, 0) == -TWEAK_ERR_INVAL);
    /* Fixed placement abutting, not overlapping, existing regions succeeds. */
    CHECK(SYS3(TWEAK_SYS_VM_RESERVE, B + 16 * 4096, 4096, RW) == (i64)(B + 16 * 4096));
    CHECK(SYS3(TWEAK_SYS_VM_RESERVE, B - 4096, 4096, RW) == (i64)(B - 4096));
    CHECK(SYS3(TWEAK_SYS_VM_RESERVE, B - 4096, 8192, RW) == -TWEAK_ERR_STATE);
    CHECK(SYS3(TWEAK_SYS_VM_RESERVE, 0x800000, 0x200000, RW) == 0x800000); /* gap between fixed windows */
    CHECK(SYS3(TWEAK_SYS_VM_RESERVE, 0x7FF000, 0x2000, RW) == -TWEAK_ERR_STATE);
    /* Release of the mixed region frees exactly the frames it owns: pages
     * never written share the zero page, freed once nothing maps it. */
    CHECK(arch_user_zcow_break(p->cr3, B, &p->pages) == 1);
    long owned = 0;
    for (u64 va = B; va < B + 16 * 4096; va += 4096) {
        u64 l = 0;
        if (arch_user_probe(p->cr3, va, &l, 0) == 0 && (l & 0x000FFFFFFFFFF000ULL) != arch_zero_frame()) {
            owned++;
        }
    }
    CHECK(owned == 1);
    long before = sim_live;
    int had_zero = arch_zero_frame() != 0;
    CHECK(SYS1(TWEAK_SYS_VM_RELEASE, B) == 0 &&
          sim_live == before - owned - (had_zero && !arch_zero_frame() ? 1 : 0));
    CHECK(SYS3(TWEAK_SYS_VM_QUERY, B + 12 * 4096, q, 48) == 0 && q->state == TWEAK_VM_STATE_FREE);
    /* Re-reserve and recommit the same addresses: fresh zero pages. */
    CHECK(SYS3(TWEAK_SYS_VM_RESERVE, B, 4096, RW) == (i64)B && SYS3(TWEAK_SYS_VM_COMMIT, B, 4096, RW) == 0);
    CHECK(upage(p, B)[0] == 0 && upage(p, B)[4095] == 0);
    (void)frames0;
    reset_world("review-vm");
}

static void test_review_exceptions(void) {
    /* Process killed from outside while one thread is inside its handler and
     * another is blocked: exception state is torn down with the thread. */
    Process *p = start("r-exc");
    Thread *t = me();
    Process *q = proc_create("r-exc-k", user_m4_child_elf, user_m4_child_elf_len, 1, -1);
    u8 *stack = ubuf(p, 4096);
    CHECK(SYS1(TWEAK_SYS_EXC_HANDLER, 0x401000) == 0);
    i64 ev = SYS1(TWEAK_SYS_EVENT_CREATE, 0);
    InterruptFrame *f = t->frame;
    f->vector = 14;
    f->rsp = (u64)(uptr)stack + 4096;
    CHECK(process_resume_frame(f) == f && t->in_exception);
    SYS2(TWEAK_SYS_WAIT_ONE, ev, INF); /* handler blocks */
    CHECK(t->state == PROC_BLOCKED && t->in_exception);
    Thread *qt = me();
    CHECK(qt->proc == q && kobj_ref(&p->obj) == 0 && kobj_ref(&t->obj) == 0);
    i64 ph = handle_install(&q->handles, HANDLE_PROC, (u64)proc_index(p), p->pid, &p->obj, HANDLE_RIGHT_MANAGE);
    CHECK(kobj_ref(&p->obj) == 0);
    CHECK(SYS2(TWEAK_SYS_PROCESS_TERMINATE, ph, 4) == 0);
    CHECK(p->state == PSTATE_DEAD && t->state == PROC_DEAD && !t->in_exception && t->exit_reason == TWEAK_EXIT_KILLED);
    CHECK(sync_live_events() == 0);
    kobj_unref(&t->obj);
    kobj_unref(&p->obj);
    reset_world("review-exc");
    /* EXC_RETURN may not resume into the kernel half through any register path. */
    p = start("r-exc2");
    t = me();
    stack = ubuf(p, 4096);
    SYS1(TWEAK_SYS_EXC_HANDLER, 0x401000);
    f = t->frame;
    f->vector = 13;
    f->rsp = (u64)(uptr)stack + 4096;
    CHECK(process_resume_frame(f) == f);
    TweakExceptionRecord *r = (TweakExceptionRecord *)(uptr)f->rdi;
    u64 recp = f->rdi;
    u64 bad[] = {0, TWEAK_USER_LIMIT, TWEAK_HHDM_BASE, TWEAK_KERNEL_VMA, 0xFFFFFFFFFFFFFFFFULL};
    for (unsigned i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        r->rip = bad[i];
        CHECK(SYS2(TWEAK_SYS_EXC_RETURN, recp, TWEAK_EXC_CONTINUE) == -TWEAK_ERR_INVAL && t->in_exception);
    }
    r->rip = 0x400000;
    r->rsp = TWEAK_KERNEL_VMA;
    CHECK(SYS2(TWEAK_SYS_EXC_RETURN, recp, TWEAK_EXC_CONTINUE) == -TWEAK_ERR_INVAL);
    r->rsp = 0x7FF000;
    r->size = 184;
    CHECK(SYS2(TWEAK_SYS_EXC_RETURN, recp, TWEAK_EXC_CONTINUE) == -TWEAK_ERR_INVAL);
    r->size = 192;
    r->rflags = (3ULL << 12) | (1ULL << 14) | (1ULL << 16) | (1ULL << 17) | (1ULL << 19) | (1ULL << 20);
    f = t->frame;
    f->rax = TWEAK_SYS_EXC_RETURN;
    f->rdi = recp;
    f->rsi = TWEAK_EXC_CONTINUE;
    syscall_dispatch(f);
    CHECK(f->rflags == 0x202 && f->cs == TWEAK_USER_CS && f->ss == TWEAK_USER_SS && f->rip == 0x400000);
    CHECK(SYS2(TWEAK_SYS_EXC_RETURN, recp, TWEAK_EXC_CONTINUE) == -TWEAK_ERR_STATE);
    reset_world("review-exc2");
}

static void test_abi(void) {
    start("t-abi");
    CHECK(SYS0(TWEAK_SYS_ABI) == 2 && SYS1(TWEAK_SYS_ABI_INFO, 0) == 2 && SYS1(TWEAK_SYS_ABI_INFO, 1) >= 48);
    CHECK((SYS1(TWEAK_SYS_ABI_INFO, 2) & 0x3FF) == 0x3FF && SYS1(TWEAK_SYS_ABI_INFO, 3) == -TWEAK_ERR_INVAL);
    CHECK(SYS0(TWEAK_SYS_COUNT) == -TWEAK_ERR_NOSYS && SYS0(0xFFFFFFFFFFFFFFFFULL) == -TWEAK_ERR_NOSYS);
    CHECK(SYS1(TWEAK_SYS_HANDLE_INFO, 0) == -TWEAK_ERR_BADH && SYS1(TWEAK_SYS_HANDLE_INFO, -1) == -TWEAK_ERR_BADH);
    CHECK(SYS3(TWEAK_SYS_EXIT_INFO, 0x101, 0, 32) == -TWEAK_ERR_BADH);
    CHECK(tweak_syscall_supported(TWEAK_SYS_ABI_INFO) && !tweak_syscall_supported(TWEAK_SYS_COUNT));
    CHECK(TWEAK_SYS_THREAD_CREATE == 19 && TWEAK_SYS_ABI_INFO == 47 && TWEAK_SYS_DUP_PORT == 18);
    CHECK(sizeof(TweakExitInfo) == 32 && sizeof(TweakVmInfo) == 48 && sizeof(TweakExceptionRecord) == 192);
    reset_world("abi");
}

/* --------------------------------------------- unwinding and exhaustion */

static void test_unwind(void) {
    /* Process creation failing at every allocation leaves nothing behind. */
    for (long budget = 0; budget < 40; budget++) {
        long frames = sim_live;
        sim_budget = budget;
        Process *p = proc_create("t-oom", user_m4_child_elf, user_m4_child_elf_len, 1, -1);
        sim_budget = -1;
        if (p) {
            CHECK(budget > 20);
            process_kill(p, 0, TWEAK_EXIT_KILLED, 0);
            break;
        }
        CHECK(sim_live == frames && proc_records_live() == 0 && thread_records_live() == 0);
    }
    reset_world("proc-oom");
    /* Thread creation when the kernel heap is exhausted. */
    Process *p = start("t-heap");
    static void *hog[2048]; /* more than the test heap holds */
    int n = 0;
    SYS0(TWEAK_SYS_THREAD_SELF); /* syscall entry reclaims deferred kernel stacks first */
    while (n < 2048 && (hog[n] = kmalloc(16384)) != 0) n++;
    u32 refs = p->obj.refs, live = thread_records_live();
    i64 oom = spawn_thread();
    if (oom != -TWEAK_ERR_NOMEM) printf("heap oom spawn -> %lld (hogs %d)\n", (long long)oom, n);
    CHECK(oom == -TWEAK_ERR_NOMEM && p->obj.refs == refs && thread_records_live() == live);
    while (n) kfree(hog[--n]);
    i64 h = spawn_thread();
    CHECK(h > 0);
    /* Handle table full: thread creation refuses before creating anything. */
    i64 fill[16];
    int k = 0;
    while ((fill[k] = SYS1(TWEAK_SYS_EVENT_CREATE, 0)) > 0) k++;
    live = thread_records_live();
    CHECK(spawn_thread() == -TWEAK_ERR_NOMEM && thread_records_live() == live);
    reset_world("heap");
    /* Global thread table exhaustion across processes. */
    Process *a = start("t-cap-a");
    Process *b = proc_create("t-cap-b", user_m4_child_elf, user_m4_child_elf_len, 1, -1);
    Process *c = proc_create("t-cap-c", user_m4_child_elf, user_m4_child_elf_len, 1, -1);
    (void)a;
    CHECK(b && c);
    int made = 0;
    i64 r;
    while ((r = spawn_thread()) > 0) {
        SYS1(TWEAK_SYS_CLOSE, r);
        made++;
    }
    CHECK(r == -TWEAK_ERR_NOMEM && made == PROC_THREAD_MAX - 1 && thread_records_live() == PROC_THREAD_MAX + 2);
    Thread *bt = 0;
    for (int i = 0; i < THREAD_CAP; i++)
        if (thread_slot(i)->proc == b) bt = thread_slot(i);
    CHECK(run_as(bt));
    made = 0;
    while ((r = spawn_thread()) > 0) {
        SYS1(TWEAK_SYS_CLOSE, r);
        made++;
    }
    CHECK(r == -TWEAK_ERR_NOMEM && thread_records_live() == THREAD_CAP);
    reset_world("thread-cap");
}

int main(void) {
    static u8 arena[24 << 20] __attribute__((aligned(16)));
    heap_init(arena, sizeof(arena), sizeof(arena), 0);
    u64 kernel = pmm_alloc();
    memset(arch_page_pointer(kernel, 0), 0, 4096);
    arch_paging_init(kernel);
    arch_paging_use_hhdm();
    g_baseline_frames = sim_live;
    jmp_buf halt;
    sim_halt_jmp = &halt;
    if (setjmp(halt)) {
        printf("FAIL: kernel halted unexpectedly\n");
        failed++;
        printf("M4 host: %d passed, %d failed\n", passed, failed);
        return 1;
    }
    test_thread_model();
    test_lifecycle();
    test_tls_fpu();
    test_waits();
    test_blocking_ownership();
    test_dup();
    test_vm();
    test_sections();
    test_exceptions();
    test_terminate();
    test_abi();
    test_unwind();
    test_review_waits();
    test_wake_boost();
    test_review_types();
    test_review_sections();
    test_review_vm();
    test_review_exceptions();
    printf("M4 host: %d passed, %d failed\n", passed, failed);
    return failed != 0;
}

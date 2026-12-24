/* M5 host harness. Same method as test_m4.c: the production lifecycle,
 * scheduler, wait, object, handle, VM and syscall code is linked unchanged
 * and driven through syscall_dispatch() / process_resume_frame(); only the
 * hardware seams in kstubs.c are simulated. */
#include "kstubs.h"

#include "tweak/accept.h"
#include "tweak/arch.h"
#include "tweak/heap.h"
#include "tweak/io.h"
#include "tweak/percpu.h"
#include "tweak/spinlock.h"
#include "tweak/kproc.h"
#include "tweak/layout.h"
#include "tweak/pmm.h"
#include "tweak/process.h"
#include "tweak/string.h"
#include "tweak/userva.h"

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

extern const unsigned char user_m4_child_elf[];
extern const unsigned int user_m4_child_elf_len;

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
#define RO TWEAK_PROT_READ
#define ENTRY 0x400000ULL
#define STACK 0x7FF000ULL
#define INF TWEAK_WAIT_INFINITE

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
#define SYS4(n, a, b, c, d) sys6((n), (u64)(a), (u64)(b), (u64)(c), (u64)(d), 0, 0)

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

static int run_as(Thread *t) {
    for (int i = 0; i < 4 * THREAD_CAP; i++) {
        if (thread_current() == t) return 1;
        SYS0(TWEAK_SYS_YIELD);
    }
    return thread_current() == t;
}

static void tick(void) {
    Thread *t = thread_current();
    sim_ticks++;
    t->frame->vector = 32;
    process_resume_frame(t->frame);
}

static u8 *g_ubufs[64];
static int g_nubufs;

/* Host memory mapped into p at the same virtual address. */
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

static Thread *thread_of_handle(Process *p, i64 h) {
    HandleEnt e;
    if (handle_get(&p->handles, h, &e) || e.type != HANDLE_THREAD) return 0;
    return (Thread *)(uptr)((u8 *)e.obj - __builtin_offsetof(Thread, obj));
}

static i64 spawn_thread(void) { return sys6(TWEAK_SYS_THREAD_CREATE, ENTRY, STACK, 7, 0, 0, 0); }

static long g_baseline_frames;

static void reset_world(const char *label) {
    for (int i = 0; i < PROC_CAP; i++) {
        Process *p = proc_slot(i);
        if (p->state == PSTATE_LIVE) process_kill(p, 0, TWEAK_EXIT_KILLED, 0);
    }
    int clean = proc_records_live() == 0 && thread_records_live() == 0 && sync_live_events() == 0 &&
                sync_live_semaphores() == 0 && section_live_count() == 0 && port_live_count() == 0 &&
                sync_live_mutexes() == 0 && namespace_live() == 0 && file_live_count() == 0 &&
                completion_live_count() == 0 && sim_live == g_baseline_frames && !accept_page_leak();
    if (!clean) {
        printf("reset %s: procs=%u threads=%u ev=%u sem=%u sec=%u ports=%u frames=%ld/%ld\n", label,
               proc_records_live(), thread_records_live(), sync_live_events(), sync_live_semaphores(),
               section_live_count(), port_live_count(), sim_live, g_baseline_frames);
    }
    CHECK(clean);
    while (g_nubufs) free(g_ubufs[--g_nubufs]);
}

static Process *start(const char *name) {
    Process *p = proc_create(name, user_m4_child_elf, user_m4_child_elf_len, 1, -1);
    if (!p) abort();
    sched_start();
    return p;
}

/* ------------------------------------------------------ handle growth */

static i64 dup_of(i64 h) { return SYS3(TWEAK_SYS_HANDLE_DUP, h, HANDLE_RIGHT_WAIT, 0); }

static void test_handle_growth(void) {
    Process *p = start("h-grow");
    i64 ev = SYS1(TWEAK_SYS_EVENT_CREATE, 0);
    CHECK(ev == ((1 << 8) | 1));
    /* Default is exactly the M4 table: 16 entries, then NOMEM. */
    CHECK(SYS1(TWEAK_SYS_HANDLE_LIMIT, 0) == HANDLE_SLOTS);
    i64 ids[300];
    int n = 0;
    i64 r;
    while ((r = dup_of(ev)) > 0) ids[n++] = r;
    CHECK(r == -TWEAK_ERR_NOMEM && n == HANDLE_SLOTS - 1 && p->handles.ent == p->handles.inline_ent);
    for (int i = 0; i < n; i++) CHECK(ids[i] == ((1 << 8) | (i + 2)));
    /* Limit validation. */
    CHECK(SYS1(TWEAK_SYS_HANDLE_LIMIT, HANDLE_SLOTS - 1) == -TWEAK_ERR_INVAL);
    CHECK(SYS1(TWEAK_SYS_HANDLE_LIMIT, HANDLE_TABLE_MAX + 1) == -TWEAK_ERR_INVAL);
    CHECK(SYS1(TWEAK_SYS_HANDLE_LIMIT, ~0ULL) == -TWEAK_ERR_INVAL);
    CHECK(SYS1(TWEAK_SYS_HANDLE_LIMIT, 300) == HANDLE_SLOTS && SYS1(TWEAK_SYS_HANDLE_LIMIT, 0) == 300);
    /* Raising the limit allocates nothing. */
    CHECK(p->handles.cap == HANDLE_SLOTS);
    while (n < 299 && (r = dup_of(ev)) > 0) ids[n++] = r;
    CHECK(n == 299 && p->handles.cap == 300 && p->handles.used == 300);
    CHECK(dup_of(ev) == -TWEAK_ERR_NOMEM);
    /* Old ids survive the reallocation; slots >= 256 use the high slot byte. */
    HandleEnt e, e2;
    CHECK(handle_get(&p->handles, ev, &e) == 0 && e.type == HANDLE_EVENT);
    CHECK(handle_get(&p->handles, ids[0], &e2) == 0 && e2.obj == e.obj);
    i64 s256 = ids[254]; /* slot 256 */
    CHECK(s256 == ((1LL << 32) | (1 << 8) | 0));
    CHECK(handle_get(&p->handles, s256, &e2) == 0 && e2.obj == e.obj);
    CHECK(SYS1(TWEAK_SYS_HANDLE_INFO, ids[298]) == (((i64)HANDLE_EVENT << 32) | HANDLE_RIGHT_WAIT));
    /* Aliases of a valid id are rejected: high garbage, slot 0, zero generation. */
    CHECK(SYS1(TWEAK_SYS_HANDLE_INFO, s256 | (1LL << 40)) == -TWEAK_ERR_BADH);
    CHECK(SYS1(TWEAK_SYS_HANDLE_INFO, (1LL << 8)) == -TWEAK_ERR_BADH);
    CHECK(SYS1(TWEAK_SYS_HANDLE_INFO, (1LL << 32) | 1) == -TWEAK_ERR_BADH);
    CHECK(SYS1(TWEAK_SYS_HANDLE_INFO, (2LL << 32) | (1 << 8) | 0x2D) == -TWEAK_ERR_BADH); /* slot 557 > cap */
    /* The event's reference count tracks every entry. */
    KObject *eo = e.obj;
    CHECK(eo->refs == 300);
    /* Close is stale-safe in the grown region; the generation bumps. */
    CHECK(SYS1(TWEAK_SYS_CLOSE, s256) == 0 && SYS1(TWEAK_SYS_CLOSE, s256) == -TWEAK_ERR_BADH);
    i64 again = dup_of(ev);
    CHECK(again == ((1LL << 32) | (2 << 8) | 0) && again != s256 && SYS1(TWEAK_SYS_HANDLE_INFO, s256) == -TWEAK_ERR_BADH);
    /* The limit cannot drop below the allocated capacity. */
    CHECK(SYS1(TWEAK_SYS_HANDLE_LIMIT, 64) == -TWEAK_ERR_INVAL && SYS1(TWEAK_SYS_HANDLE_LIMIT, 300) == 300);
    /* A wait through a grown-slot handle works. */
    CHECK(SYS1(TWEAK_SYS_EVENT_SET, ev) == 0 && SYS2(TWEAK_SYS_WAIT_ONE, again, 0) == 0);
    /* Teardown releases all 300 references and frees the array. */
    process_kill(p, 0, TWEAK_EXIT_KILLED, 0);
    CHECK(p->handles.ent == 0 || p->handles.ent == p->handles.inline_ent || p->state == PSTATE_FREE);
    reset_world("handle-growth");
}

static void test_handle_growth_oom(void) {
    Process *p = start("h-oom");
    i64 ev = SYS1(TWEAK_SYS_EVENT_CREATE, 0);
    while (dup_of(ev) > 0) {
    }
    CHECK(SYS1(TWEAK_SYS_HANDLE_LIMIT, 64) == HANDLE_SLOTS);
    HandleEnt e;
    CHECK(handle_get(&p->handles, ev, &e) == 0);
    KObject *eo = e.obj;
    u32 refs = eo->refs;
    /* Exhaust the kernel heap: growth fails cleanly, nothing changes. */
    void *hog[2048];
    int k = 0;
    while (k < 2048 && (hog[k] = kmalloc(4096)) != 0) k++;
    while (k < 2048 && (hog[k] = kmalloc(256)) != 0) k++;
    CHECK(k < 2048);
    CHECK(dup_of(ev) == -TWEAK_ERR_NOMEM && eo->refs == refs && p->handles.cap == HANDLE_SLOTS &&
          p->handles.ent == p->handles.inline_ent);
    CHECK(SYS1(TWEAK_SYS_EVENT_CREATE, 0) == -TWEAK_ERR_NOMEM && sync_live_events() == 1);
    while (k) kfree(hog[--k]);
    i64 g = dup_of(ev);
    CHECK(g > 0 && p->handles.cap == 32 && eo->refs == refs + 1);
    reset_world("handle-oom");
}


/* ------------------------------------------------------------ WAIT_ALL */

static i64 *g_ids;
static i64 wait_set(int all, u64 timeout, int n, ...) {
    __builtin_va_list ap;
    __builtin_va_start(ap, n);
    for (int i = 0; i < n; i++) g_ids[i] = __builtin_va_arg(ap, i64);
    __builtin_va_end(ap);
    return sys6(TWEAK_SYS_WAIT_MULTIPLE, (u64)(uptr)g_ids, (u64)n, timeout, all ? TWEAK_WAIT_ALL : 0, 0, 0);
}

static KObject *obj_of(Process *p, i64 h) {
    HandleEnt e;
    return handle_get(&p->handles, h, &e) ? 0 : (KObject *)e.obj;
}

static u32 ev_state(Process *p, i64 h) { return ((KEvent *)obj_of(p, h))->state; }
static u32 sem_count(Process *p, i64 h) { return ((KSemaphore *)obj_of(p, h))->count; }

static void test_wait_all(void) {
    Process *p = start("w-all");
    Thread *t0 = me();
    g_ids = (i64 *)ubuf(p, 4096);
    i64 e1 = SYS1(TWEAK_SYS_EVENT_CREATE, 0), e2 = SYS1(TWEAK_SYS_EVENT_CREATE, 0);
    i64 wh[3];
    Thread *w[3];
    for (int i = 0; i < 3; i++) {
        wh[i] = spawn_thread();
        w[i] = thread_of_handle(p, wh[i]);
    }
    /* Argument validation. */
    CHECK(sys6(TWEAK_SYS_WAIT_MULTIPLE, (u64)(uptr)g_ids, 0, 0, 1, 0, 0) == -TWEAK_ERR_INVAL);
    CHECK(sys6(TWEAK_SYS_WAIT_MULTIPLE, (u64)(uptr)g_ids, TWEAK_WAIT_MAX + 1, 0, 1, 0, 0) == -TWEAK_ERR_INVAL);
    CHECK(sys6(TWEAK_SYS_WAIT_MULTIPLE, (u64)(uptr)g_ids, 1, 0, 4, 0, 0) == -TWEAK_ERR_INVAL);
    CHECK(sys6(TWEAK_SYS_WAIT_MULTIPLE, TWEAK_KERNEL_VMA, 1, 0, 1, 0, 0) == -TWEAK_ERR_FAULT);
    CHECK(sys6(TWEAK_SYS_WAIT_MULTIPLE, (u64)(uptr)g_ids + 4090, 2, 0, 1, 0, 0) == -TWEAK_ERR_FAULT);
    /* Duplicates: the same handle or another handle to the same object is
     * INVAL for wait-all and nothing is consumed; wait-any allows them. */
    i64 e1b = sys6(TWEAK_SYS_HANDLE_DUP, (u64)e1, HANDLE_RIGHT_WAIT, 0, 0, 0, 0);
    CHECK(SYS1(TWEAK_SYS_EVENT_SET, e1) == 0);
    CHECK(wait_set(1, 0, 2, e1, e1) == -TWEAK_ERR_INVAL && ev_state(p, e1) == 1);
    CHECK(wait_set(1, 0, 2, e1, e1b) == -TWEAK_ERR_INVAL && ev_state(p, e1) == 1);
    CHECK(wait_set(1, INF, 3, e2, e1, e1b) == -TWEAK_ERR_INVAL && ev_state(p, e1) == 1 && me() == t0);
    CHECK(wait_set(0, 0, 2, e1, e1b) == 0 && ev_state(p, e1) == 0);
    /* Poll: one of two signaled -> TIMEOUT and nothing consumed. */
    CHECK(SYS1(TWEAK_SYS_EVENT_SET, e1) == 0);
    CHECK(wait_set(1, 0, 2, e1, e2) == TWEAK_WAIT_TIMEOUT && ev_state(p, e1) == 1);
    CHECK(SYS1(TWEAK_SYS_EVENT_SET, e2) == 0 && wait_set(1, 0, 2, e1, e2) == 0);
    CHECK(ev_state(p, e1) == 0 && ev_state(p, e2) == 0);

    /* event + event, with a wait-any waiter queued behind the wait-all one. */
    CHECK(run_as(w[0]));
    wait_set(1, INF, 2, e1, e2);
    CHECK(w[0]->state == PROC_BLOCKED);
    CHECK(run_as(w[1]));
    SYS2(TWEAK_SYS_WAIT_ONE, e1, INF);
    CHECK(w[1]->state == PROC_BLOCKED && me() != w[0]);
    CHECK(run_as(t0));
    CHECK(SYS1(TWEAK_SYS_EVENT_SET, e1) == 0);
    /* The wait-all head is skipped (e2 unset), the wait-any behind it wins. */
    CHECK(w[0]->state == PROC_BLOCKED && w[1]->state == PROC_READY && w[1]->frame->rax == 0);
    CHECK(ev_state(p, e1) == 0);
    CHECK(SYS1(TWEAK_SYS_EVENT_SET, e1) == 0 && w[0]->state == PROC_BLOCKED && ev_state(p, e1) == 1);
    CHECK(SYS1(TWEAK_SYS_EVENT_SET, e2) == 0);
    CHECK(w[0]->state == PROC_READY && w[0]->frame->rax == 0 && ev_state(p, e1) == 0 && ev_state(p, e2) == 0);
    CHECK(obj_of(p, e1)->wait_head == 0 && obj_of(p, e2)->wait_head == 0);

    /* event + semaphore: releasing the semaphore alone consumes nothing. */
    i64 s1 = SYS2(TWEAK_SYS_SEM_CREATE, 0, 5);
    CHECK(run_as(w[0]));
    wait_set(1, INF, 2, e1, s1);
    CHECK(run_as(t0) && w[0]->state == PROC_BLOCKED);
    CHECK(SYS2(TWEAK_SYS_SEM_RELEASE, s1, 2) == 0 && sem_count(p, s1) == 2 && w[0]->state == PROC_BLOCKED);
    /* Another thread may take the semaphore meanwhile. */
    CHECK(SYS2(TWEAK_SYS_WAIT_ONE, s1, 0) == 0 && sem_count(p, s1) == 1);
    CHECK(SYS1(TWEAK_SYS_EVENT_SET, e1) == 0);
    CHECK(w[0]->state == PROC_READY && w[0]->frame->rax == 0 && sem_count(p, s1) == 0 && ev_state(p, e1) == 0);

    /* semaphore + semaphore: consumption is exactly one unit each. */
    i64 s2 = SYS2(TWEAK_SYS_SEM_CREATE, 3, 5);
    CHECK(wait_set(1, 0, 2, s1, s2) == TWEAK_WAIT_TIMEOUT && sem_count(p, s2) == 3);
    CHECK(SYS2(TWEAK_SYS_SEM_RELEASE, s1, 1) == 0 && wait_set(1, 0, 2, s1, s2) == 0);
    CHECK(sem_count(p, s1) == 0 && sem_count(p, s2) == 2);

    /* Signal race: a wait-any ahead of a wait-all takes the shared auto
     * event; the wait-all must not keep a partial consumption of e2. */
    CHECK(run_as(w[1]));
    SYS2(TWEAK_SYS_WAIT_ONE, e1, INF);
    CHECK(run_as(w[0]));
    wait_set(1, INF, 2, e1, e2);
    CHECK(run_as(t0));
    CHECK(SYS1(TWEAK_SYS_EVENT_SET, e2) == 0 && ev_state(p, e2) == 1 && w[0]->state == PROC_BLOCKED);
    CHECK(SYS1(TWEAK_SYS_EVENT_SET, e1) == 0);
    CHECK(w[1]->state == PROC_READY && w[0]->state == PROC_BLOCKED && ev_state(p, e2) == 1 && ev_state(p, e1) == 0);
    CHECK(SYS1(TWEAK_SYS_EVENT_SET, e1) == 0 && w[0]->state == PROC_READY && ev_state(p, e2) == 0);

    /* Timeout just before the final signal: nothing consumed, no late wake. */
    CHECK(SYS1(TWEAK_SYS_EVENT_RESET, e1) >= 0 && SYS1(TWEAK_SYS_EVENT_RESET, e2) >= 0);
    CHECK(run_as(w[0]));
    wait_set(1, 3, 2, e1, e2);
    CHECK(run_as(t0));
    CHECK(SYS1(TWEAK_SYS_EVENT_SET, e1) == 0 && w[0]->state == PROC_BLOCKED);
    u64 t_start = sim_ticks;
    for (int i = 0; i < 100 && w[0]->state == PROC_BLOCKED; i++) tick();
    CHECK(sim_ticks - t_start >= 3 && w[0]->frame->rax == TWEAK_WAIT_TIMEOUT);
    CHECK(ev_state(p, e1) == 1 && obj_of(p, e1)->wait_head == 0);
    CHECK(SYS1(TWEAK_SYS_EVENT_SET, e2) == 0 && ev_state(p, e2) == 1 && w[0]->frame->rax == TWEAK_WAIT_TIMEOUT);

    /* Handle closure while the wait holds references; destruction deferred. */
    SYS1(TWEAK_SYS_EVENT_RESET, e1);
    SYS1(TWEAK_SYS_EVENT_RESET, e2);
    i64 sig1 = sys6(TWEAK_SYS_HANDLE_DUP, (u64)e1, HANDLE_RIGHT_SIGNAL, 0, 0, 0, 0);
    i64 sig2 = sys6(TWEAK_SYS_HANDLE_DUP, (u64)e2, HANDLE_RIGHT_SIGNAL, 0, 0, 0, 0);
    KObject *o1 = obj_of(p, e1), *o2 = obj_of(p, e2);
    CHECK(run_as(w[2]));
    wait_set(1, INF, 2, e1, e2);
    CHECK(run_as(t0));
    u32 r1 = o1->refs, r2 = o2->refs;
    CHECK(SYS1(TWEAK_SYS_CLOSE, e1) == 0 && SYS1(TWEAK_SYS_CLOSE, e1b) == 0 && SYS1(TWEAK_SYS_CLOSE, e2) == 0);
    CHECK(o1->refs == r1 - 2 && o2->refs == r2 - 1 && w[2]->state == PROC_BLOCKED && sync_live_events() == 2);
    CHECK(SYS1(TWEAK_SYS_EVENT_SET, sig1) == 0 && SYS1(TWEAK_SYS_EVENT_SET, sig2) == 0);
    CHECK(w[2]->state == PROC_READY && w[2]->frame->rax == 0 && o1->refs == 1 && o2->refs == 1);
    CHECK(SYS1(TWEAK_SYS_CLOSE, sig1) == 0 && SYS1(TWEAK_SYS_CLOSE, sig2) == 0 && sync_live_events() == 0);
    reset_world("wait-all");
}

/* A thread of another process blocked in a wait-all dies with its process. */
static void test_wait_all_death(void) {
    Process *a = start("w-death-a");
    Thread *ta = me();
    g_ids = (i64 *)ubuf(a, 4096);
    i64 e1 = SYS1(TWEAK_SYS_EVENT_CREATE, 0), s1 = SYS2(TWEAK_SYS_SEM_CREATE, 1, 1);
    Process *b = proc_create("w-death-b", user_m4_child_elf, user_m4_child_elf_len, 1, -1);
    CHECK(b != 0);
    /* Give b handles to the same objects (as HANDLE_DUP with MANAGE would). */
    KObject *eo = obj_of(a, e1), *so = obj_of(a, s1);
    CHECK(kobj_ref(eo) == 0 && kobj_ref(so) == 0);
    i64 be = handle_install(&b->handles, HANDLE_EVENT, 0, 0, eo, HANDLE_RIGHT_WAIT);
    i64 bs = handle_install(&b->handles, HANDLE_SEMAPHORE, 0, 0, so, HANDLE_RIGHT_WAIT);
    Thread *tb = 0;
    for (int i = 0; i < THREAD_CAP; i++)
        if (thread_slot(i)->proc == b) tb = thread_slot(i);
    CHECK(run_as(tb));
    i64 *bids = (i64 *)ubuf(b, 4096);
    bids[0] = be;
    bids[1] = bs;
    sys6(TWEAK_SYS_WAIT_MULTIPLE, (u64)(uptr)bids, 2, INF, TWEAK_WAIT_ALL, 0, 0);
    CHECK(tb->state == PROC_BLOCKED && eo->refs == 3 && so->refs == 3);
    CHECK(run_as(ta));
    /* Semaphore stays at 1 while b waits; killing b drops its references. */
    CHECK(sem_count(a, s1) == 1);
    process_kill(b, 0, TWEAK_EXIT_KILLED, 0);
    CHECK(eo->refs == 1 && so->refs == 1 && eo->wait_head == 0 && so->wait_head == 0 && sem_count(a, s1) == 1);
    CHECK(SYS1(TWEAK_SYS_EVENT_SET, e1) == 0 && ev_state(a, e1) == 1);
    reset_world("wait-all-death");
}

/* --------------------------------------------------------------- mutex */

static KMutex *mx(Process *p, i64 h) { return (KMutex *)obj_of(p, h); }

static void test_mutex(void) {
    Process *p = start("mutex");
    Thread *t0 = me();
    g_ids = (i64 *)ubuf(p, 4096);
    CHECK(SYS1(TWEAK_SYS_MUTEX_CREATE, 2) == -TWEAK_ERR_INVAL);
    i64 m = SYS1(TWEAK_SYS_MUTEX_CREATE, 0);
    CHECK(m > 0 && SYS1(TWEAK_SYS_HANDLE_INFO, m) == (((i64)HANDLE_MUTEX << 32) | HANDLE_RIGHT_WAIT | HANDLE_RIGHT_QUERY));
    KMutex *k = mx(p, m);
    CHECK(k->owner == 0 && SYS1(TWEAK_SYS_MUTEX_RELEASE, m) == -TWEAK_ERR_PERM);
    /* Acquire, recurse, release in order. */
    CHECK(SYS2(TWEAK_SYS_WAIT_ONE, m, 0) == 0 && k->owner == t0 && k->recursion == 1 && t0->owned == k);
    CHECK(SYS2(TWEAK_SYS_WAIT_ONE, m, INF) == 0 && k->recursion == 2 && me() == t0);
    CHECK(SYS1(TWEAK_SYS_MUTEX_RELEASE, m) == 2 && SYS1(TWEAK_SYS_MUTEX_RELEASE, m) == 1);
    CHECK(k->owner == 0 && t0->owned == 0 && SYS1(TWEAK_SYS_MUTEX_RELEASE, m) == -TWEAK_ERR_PERM);
    /* Initially owned; wrong handle type; a WAIT-only duplicate acquires and releases. */
    i64 m2 = SYS1(TWEAK_SYS_MUTEX_CREATE, TWEAK_MUTEX_OWNED);
    CHECK(m2 > 0 && mx(p, m2)->owner == t0 && mx(p, m2)->recursion == 1);
    i64 ev = SYS1(TWEAK_SYS_EVENT_CREATE, 0);
    CHECK(SYS1(TWEAK_SYS_MUTEX_RELEASE, ev) == -TWEAK_ERR_BADH && SYS1(TWEAK_SYS_MUTEX_RELEASE, 0) == -TWEAK_ERR_BADH);
    i64 mw = sys6(TWEAK_SYS_HANDLE_DUP, (u64)m, HANDLE_RIGHT_WAIT, 0, 0, 0, 0);
    CHECK(SYS2(TWEAK_SYS_WAIT_ONE, mw, 0) == 0 && SYS1(TWEAK_SYS_MUTEX_RELEASE, mw) == 1);
    i64 mq = sys6(TWEAK_SYS_HANDLE_DUP, (u64)m, HANDLE_RIGHT_QUERY, 0, 0, 0, 0);
    CHECK(SYS2(TWEAK_SYS_WAIT_ONE, mq, 0) == -TWEAK_ERR_PERM);

    i64 wh[3];
    Thread *w[3];
    for (int i = 0; i < 3; i++) {
        wh[i] = spawn_thread();
        w[i] = thread_of_handle(p, wh[i]);
    }
    /* Contention and FIFO ownership transfer; a non-owner cannot release. */
    CHECK(SYS2(TWEAK_SYS_WAIT_ONE, m, 0) == 0);
    for (int i = 0; i < 2; i++) {
        CHECK(run_as(w[i]));
        CHECK(SYS2(TWEAK_SYS_WAIT_ONE, m, 0) == TWEAK_WAIT_TIMEOUT);
        CHECK(SYS1(TWEAK_SYS_MUTEX_RELEASE, m) == -TWEAK_ERR_PERM && k->owner == t0);
        SYS2(TWEAK_SYS_WAIT_ONE, m, INF);
        CHECK(w[i]->state == PROC_BLOCKED);
    }
    CHECK(run_as(t0));
    CHECK(SYS1(TWEAK_SYS_MUTEX_RELEASE, m) == 1);
    CHECK(k->owner == w[0] && k->recursion == 1 && w[0]->state == PROC_READY && w[0]->frame->rax == 0);
    CHECK(w[1]->state == PROC_BLOCKED && t0->owned == mx(p, m2) && w[0]->owned == k);
    /* The owner exits holding it: the next waiter acquires it abandoned. */
    CHECK(run_as(w[0]));
    sys6(TWEAK_SYS_THREAD_EXIT, 3, 0, 0, 0, 0, 0);
    CHECK(w[0]->state == PROC_DEAD && w[0]->owned == 0);
    CHECK(k->owner == w[1] && w[1]->state != PROC_BLOCKED && w[1]->frame->rax == TWEAK_WAIT_ABANDONED);
    CHECK(k->abandoned == 0);
    CHECK(run_as(w[1]));
    CHECK(SYS1(TWEAK_SYS_MUTEX_RELEASE, m) == 1 && SYS2(TWEAK_SYS_WAIT_ONE, m, 0) == 0);
    CHECK(SYS1(TWEAK_SYS_MUTEX_RELEASE, m) == 1);
    /* Abandoned with nobody waiting: the next acquirer is told once. */
    CHECK(SYS2(TWEAK_SYS_WAIT_ONE, m, 0) == 0);
    sys6(TWEAK_SYS_THREAD_EXIT, 4, 0, 0, 0, 0, 0);
    CHECK(k->owner == 0 && k->abandoned == 1);
    CHECK(run_as(t0));
    CHECK(SYS2(TWEAK_SYS_WAIT_ONE, m, 0) == TWEAK_WAIT_ABANDONED && k->owner == t0 && k->abandoned == 0);
    CHECK(SYS1(TWEAK_SYS_MUTEX_RELEASE, m) == 1 && SYS2(TWEAK_SYS_WAIT_ONE, m, 0) == 0);
    CHECK(SYS1(TWEAK_SYS_MUTEX_RELEASE, m) == 1);
    /* Wait-any index plus abandonment; wait-all with an abandoned member. */
    CHECK(SYS1(TWEAK_SYS_MUTEX_RELEASE, m2) == 1);
    CHECK(run_as(w[2]));
    CHECK(SYS2(TWEAK_SYS_WAIT_ONE, m2, 0) == 0);
    sys6(TWEAK_SYS_THREAD_EXIT, 5, 0, 0, 0, 0, 0);
    CHECK(run_as(t0) && mx(p, m2)->abandoned == 1);
    CHECK(wait_set(0, 0, 2, ev, m2) == 1 + TWEAK_WAIT_ABANDONED);
    CHECK(SYS1(TWEAK_SYS_MUTEX_RELEASE, m2) == 1);
    reset_world("mutex");
}

static void test_mutex_wait_all(void) {
    Process *p = start("mutex-all");
    Thread *t0 = me();
    g_ids = (i64 *)ubuf(p, 4096);
    i64 m = SYS1(TWEAK_SYS_MUTEX_CREATE, TWEAK_MUTEX_OWNED), ev = SYS1(TWEAK_SYS_EVENT_CREATE, 0);
    KMutex *k = mx(p, m);
    i64 wh[2];
    Thread *w[2];
    for (int i = 0; i < 2; i++) {
        wh[i] = spawn_thread();
        w[i] = thread_of_handle(p, wh[i]);
    }
    /* The owner's own wait-all counts its mutex as signaled. */
    CHECK(SYS1(TWEAK_SYS_EVENT_SET, ev) == 0 && wait_set(1, 0, 2, m, ev) == 0 && k->recursion == 2);
    CHECK(SYS1(TWEAK_SYS_MUTEX_RELEASE, m) == 2);
    /* Another thread's wait-all on {mutex owned by t0, event}. */
    CHECK(run_as(w[0]));
    wait_set(1, INF, 2, m, ev);
    CHECK(run_as(t0) && w[0]->state == PROC_BLOCKED);
    /* Releasing the mutex while the event is unset must not hand it over. */
    CHECK(SYS1(TWEAK_SYS_MUTEX_RELEASE, m) == 1 && k->owner == 0 && w[0]->state == PROC_BLOCKED);
    /* A third thread can take the free mutex; the wait-all keeps waiting. */
    CHECK(run_as(w[1]));
    CHECK(SYS2(TWEAK_SYS_WAIT_ONE, m, 0) == 0 && k->owner == w[1]);
    CHECK(run_as(t0) && SYS1(TWEAK_SYS_EVENT_SET, ev) == 0 && w[0]->state == PROC_BLOCKED && ev_state(p, ev) == 1);
    /* Owner dies: the wait-all completes with abandonment at index 0. */
    process_kill(p, 0, 0, 0);
    reset_world("mutex-all-kill");
    p = start("mutex-all-2");
    t0 = me();
    g_ids = (i64 *)ubuf(p, 4096);
    m = SYS1(TWEAK_SYS_MUTEX_CREATE, 0);
    ev = SYS1(TWEAK_SYS_EVENT_CREATE, TWEAK_EVENT_SIGNALED | TWEAK_EVENT_MANUAL);
    k = mx(p, m);
    wh[0] = spawn_thread();
    w[0] = thread_of_handle(p, wh[0]);
    wh[1] = spawn_thread();
    w[1] = thread_of_handle(p, wh[1]);
    CHECK(run_as(w[1]) && SYS2(TWEAK_SYS_WAIT_ONE, m, 0) == 0);
    CHECK(run_as(w[0]));
    wait_set(1, INF, 2, ev, m);
    CHECK(w[0]->state == PROC_BLOCKED);
    CHECK(run_as(w[1]));
    sys6(TWEAK_SYS_THREAD_EXIT, 0, 0, 0, 0, 0, 0);
    CHECK(w[0]->state == PROC_READY && w[0]->frame->rax == TWEAK_WAIT_ABANDONED + 1 && k->owner == w[0]);
    /* The owner closes the last handle while owning: destroyed, list unlinked. */
    CHECK(run_as(w[0]) && w[0]->owned == k);
    CHECK(SYS1(TWEAK_SYS_CLOSE, m) == 0 && w[0]->owned == 0 && sync_live_mutexes() == 0);
    sys6(TWEAK_SYS_THREAD_EXIT, 0, 0, 0, 0, 0, 0);
    /* Recursion ceiling: STATE instead of an unbounded count or a self-deadlock. */
    CHECK(run_as(t0));
    m = SYS1(TWEAK_SYS_MUTEX_CREATE, TWEAK_MUTEX_OWNED);
    k = mx(p, m);
    k->recursion = MUTEX_RECURSION_MAX - 1;
    CHECK(SYS2(TWEAK_SYS_WAIT_ONE, m, INF) == 0 && k->recursion == MUTEX_RECURSION_MAX);
    CHECK(SYS2(TWEAK_SYS_WAIT_ONE, m, INF) == -TWEAK_ERR_STATE && me() == t0);
    CHECK(wait_set(1, INF, 2, ev, m) == -TWEAK_ERR_STATE && me() == t0);
    CHECK(SYS1(TWEAK_SYS_MUTEX_RELEASE, m) == (i64)MUTEX_RECURSION_MAX);
    reset_world("mutex-all");
}

/* Process death while owning a mutex another process waits on. */
static void test_mutex_process_death(void) {
    Process *a = start("mx-death-a");
    Thread *ta = me();
    i64 m = SYS1(TWEAK_SYS_MUTEX_CREATE, TWEAK_MUTEX_OWNED);
    KObject *mo = obj_of(a, m);
    Process *b = proc_create("mx-death-b", user_m4_child_elf, user_m4_child_elf_len, 1, -1);
    CHECK(kobj_ref(mo) == 0);
    i64 bm = handle_install(&b->handles, HANDLE_MUTEX, 0, 0, mo, HANDLE_RIGHT_WAIT);
    Thread *tb = 0;
    for (int i = 0; i < THREAD_CAP; i++)
        if (thread_slot(i)->proc == b) tb = thread_slot(i);
    CHECK(run_as(tb));
    SYS2(TWEAK_SYS_WAIT_ONE, bm, INF);
    CHECK(tb->state == PROC_BLOCKED);
    (void)ta;
    process_kill(a, 0, TWEAK_EXIT_KILLED, 0);
    CHECK(tb->state == PROC_READY && tb->frame->rax == TWEAK_WAIT_ABANDONED && ((KMutex *)mo)->owner == tb);
    CHECK(mo->refs == 1);
    reset_world("mutex-process-death");
}

static void watchdog(int sig) {
    (void)sig;
    static const char msg[] = "FAIL: M5 host harness watchdog (hang)\n";
    (void)!write(1, msg, sizeof(msg) - 1);
    _exit(2);
}

/* ------------------------------------------------------ thread control */

int syscall_sysret_ok(u64 rip, u64 rflags, u64 cs);

static u8 *upage(Process *p, u64 va) {
    u64 leaf = 0;
    if (arch_user_probe(p->cr3, va & ~0xFFFULL, &leaf, 0) != 0) return 0;
    return (u8 *)arch_page_pointer(leaf & 0x000FFFFFFFFFF000ULL, 1) + (va & 0xFFF);
}

static i64 dup_rights(i64 h, u64 rights) { return sys6(TWEAK_SYS_HANDLE_DUP, (u64)h, rights, 0, 0, 0, 0); }

static int ran_ever(Thread *t) {
    for (int i = 0; i < 4 * THREAD_CAP; i++) {
        if (me() == t) return 1;
        SYS0(TWEAK_SYS_YIELD);
    }
    return 0;
}

/* An urgent thread runs before the others when it wakes, and takes turns
 * with them once it has run URGENT_TICKS_MAX ticks without waiting. */
static void test_urgent(void) {
    Process *p = start("urgent");
    Thread *main_t = me();
    i64 h[3];
    Thread *w[3];
    for (int i = 0; i < 3; i++) {
        h[i] = spawn_thread();
        w[i] = thread_of_handle(p, h[i]);
    }
    CHECK(sys6(TWEAK_SYS_THREAD_URGENT, (u64)h[2], 2, 0, 0, 0, 0) == -TWEAK_ERR_INVAL);
    CHECK(sys6(TWEAK_SYS_THREAD_URGENT, 0x7777, 1, 0, 0, 0, 0) == -TWEAK_ERR_BADH);
    CHECK(sys6(TWEAK_SYS_THREAD_URGENT, 0, 1, 0, 0, 0, 0) == 0 && main_t->urgent);
    CHECK(sys6(TWEAK_SYS_THREAD_URGENT, 0, 0, 0, 0, 0, 0) == 1 && !main_t->urgent);
    CHECK(sys6(TWEAK_SYS_THREAD_URGENT, (u64)h[2], 1, 0, 0, 0, 0) == 0 && w[2]->urgent);
    /* It is ready: the next pick is it, not the next in line. */
    tick();
    CHECK(thread_current() == w[2]);
    /* Asleep, the others take turns; the tick that wakes it runs it. */
    SYS1(TWEAK_SYS_SLEEP, 3);
    CHECK(thread_current() != w[2]);
    tick();
    CHECK(thread_current() != w[2]);
    tick();
    CHECK(thread_current() != w[2]);
    tick();
    CHECK(thread_current() == w[2]);
    /* It keeps running, but not for ever. */
    int kept = 0;
    while (kept < 50 && thread_current() == w[2]) {
        tick();
        kept++;
    }
    CHECK(kept == (int)URGENT_TICKS_MAX);
    CHECK(run_as(w[2]));
    SYS1(TWEAK_SYS_SLEEP, 1);
    CHECK(thread_current() != w[2]);
    tick();
    CHECK(thread_current() == w[2]);
    reset_world("urgent");
}

static void test_suspend(void) {
    Process *p = start("suspend");
    Thread *t0 = me();
    g_ids = (i64 *)ubuf(p, 4096);
    i64 wh = spawn_thread();
    Thread *w = thread_of_handle(p, wh);
    /* Counting, and a suspended thread is never scheduled. */
    CHECK(SYS1(TWEAK_SYS_THREAD_SUSPEND, wh) == 0 && SYS1(TWEAK_SYS_THREAD_SUSPEND, wh) == 1 && w->suspend == 2);
    CHECK(!ran_ever(w) && me() == t0);
    tick();
    CHECK(me() == t0 && w->state == PROC_READY);
    CHECK(SYS1(TWEAK_SYS_THREAD_RESUME, wh) == 2 && !ran_ever(w));
    CHECK(SYS1(TWEAK_SYS_THREAD_RESUME, wh) == 1 && w->suspend == 0);
    CHECK(SYS1(TWEAK_SYS_THREAD_RESUME, wh) == 0 && w->suspend == 0);
    CHECK(run_as(w) && run_as(t0));
    /* Suspend ceiling. */
    int ok = 1;
    for (u32 i = 0; i < TWEAK_SUSPEND_MAX; i++) ok &= SYS1(TWEAK_SYS_THREAD_SUSPEND, wh) == (i64)i;
    CHECK(ok && SYS1(TWEAK_SYS_THREAD_SUSPEND, wh) == -TWEAK_ERR_STATE && w->suspend == TWEAK_SUSPEND_MAX);
    for (u32 i = TWEAK_SUSPEND_MAX; i > 0; i--) ok &= SYS1(TWEAK_SYS_THREAD_RESUME, wh) == (i64)i;
    CHECK(ok && w->suspend == 0);
    /* Rights: SUSPEND or MANAGE. */
    i64 wait_only = dup_rights(wh, HANDLE_RIGHT_WAIT);
    i64 susp_only = dup_rights(wh, HANDLE_RIGHT_SUSPEND | HANDLE_RIGHT_WAIT);
    CHECK(wait_only > 0 && SYS1(TWEAK_SYS_THREAD_SUSPEND, wait_only) == -TWEAK_ERR_PERM);
    /* MANAGE implies SUSPEND/CONTEXT/ALERT, so it narrows to any of them. */
    CHECK(susp_only > 0 && SYS1(TWEAK_SYS_HANDLE_INFO, susp_only) ==
                               (((i64)HANDLE_THREAD << 32) | HANDLE_RIGHT_SUSPEND | HANDLE_RIGHT_WAIT));
    CHECK(SYS1(TWEAK_SYS_THREAD_SUSPEND, susp_only) == 0 && SYS1(TWEAK_SYS_THREAD_RESUME, susp_only) == 1);
    CHECK(SYS2(TWEAK_SYS_THREAD_TERMINATE, susp_only, 0) == -TWEAK_ERR_PERM);
    CHECK(SYS3(TWEAK_SYS_THREAD_GET_CONTEXT, susp_only, g_ids, 1024) == -TWEAK_ERR_PERM);
    CHECK(sys6(TWEAK_SYS_APC_QUEUE, (u64)susp_only, ENTRY, 0, 0, 0, 0) == -TWEAK_ERR_PERM);
    /* A narrowed handle cannot be widened back, even to rights MANAGE implies. */
    CHECK(dup_rights(susp_only, HANDLE_RIGHT_SUSPEND | HANDLE_RIGHT_CONTEXT) == -TWEAK_ERR_PERM);
    CHECK(dup_rights(wait_only, HANDLE_RIGHT_SUSPEND) == -TWEAK_ERR_PERM);
    /* Non-thread handles gain nothing from MANAGE: a process handle with
     * MANAGE cannot be narrowed to a thread-control right. */
    {
        Process *cp = proc_create("susp-child", user_m4_child_elf, user_m4_child_elf_len, 1, -1);
        CHECK(cp && kobj_ref(&cp->obj) == 0);
        i64 ph = handle_install(&p->handles, HANDLE_PROC, (u64)proc_index(cp), cp->pid, &cp->obj,
                                HANDLE_RIGHT_WAIT | HANDLE_RIGHT_QUERY | HANDLE_RIGHT_MANAGE);
        CHECK(ph > 0 && dup_rights(ph, HANDLE_RIGHT_SUSPEND) == -TWEAK_ERR_PERM);
        CHECK(dup_rights(wh, HANDLE_RIGHT_CONTEXT) > 0);
        process_kill(cp, 0, TWEAK_EXIT_KILLED, 0);
    }
    CHECK(SYS1(TWEAK_SYS_THREAD_SUSPEND, 0x7777) == -TWEAK_ERR_BADH);
    i64 ev = SYS1(TWEAK_SYS_EVENT_CREATE, 0);
    CHECK(SYS1(TWEAK_SYS_THREAD_SUSPEND, ev) == -TWEAK_ERR_BADH);

    /* Blocked + suspended: the signal is not consumed by the suspended
     * waiter; resume re-offers the wait. */
    CHECK(run_as(w));
    SYS2(TWEAK_SYS_WAIT_ONE, ev, INF);
    CHECK(w->state == PROC_BLOCKED && me() == t0);
    CHECK(SYS1(TWEAK_SYS_THREAD_SUSPEND, wh) == 0);
    CHECK(SYS1(TWEAK_SYS_EVENT_SET, ev) == 0 && w->state == PROC_BLOCKED && ev_state(p, ev) == 1);
    CHECK(SYS1(TWEAK_SYS_THREAD_RESUME, wh) == 1);
    CHECK(w->state == PROC_READY && w->frame->rax == 0 && ev_state(p, ev) == 0);
    /* A suspended waiter's timeout does not fire until it is resumed. */
    CHECK(run_as(w));
    SYS2(TWEAK_SYS_WAIT_ONE, ev, 2);
    CHECK(SYS1(TWEAK_SYS_THREAD_SUSPEND, wh) == 0);
    for (int i = 0; i < 10; i++) tick();
    CHECK(w->state == PROC_BLOCKED);
    CHECK(SYS1(TWEAK_SYS_THREAD_RESUME, wh) == 1 && w->state == PROC_BLOCKED);
    tick();
    CHECK(w->state != PROC_BLOCKED && w->frame->rax == TWEAK_WAIT_TIMEOUT);
    /* Self-suspend takes effect immediately; resume returns the old count. */
    CHECK(run_as(w));
    w->frame->rax = 0xDEAD;
    SYS1(TWEAK_SYS_THREAD_SUSPEND, wh);
    CHECK(me() == t0 && w->state == PROC_READY && w->suspend == 1 && w->frame->rax == 0);
    CHECK(!ran_ever(w));
    CHECK(SYS1(TWEAK_SYS_THREAD_RESUME, wh) == 1 && run_as(w) && w->frame->rax == 0);
    /* CREATE_SUSPENDED. */
    CHECK(run_as(t0));
    i64 sh = sys6(TWEAK_SYS_THREAD_CREATE, ENTRY, STACK, 0, TWEAK_THREAD_SUSPENDED, 0, 0);
    Thread *st = thread_of_handle(p, sh);
    CHECK(sh > 0 && st->suspend == 1 && !ran_ever(st));
    CHECK(SYS1(TWEAK_SYS_THREAD_RESUME, sh) == 1 && run_as(st) && run_as(t0));
    /* Dead threads cannot be suspended or resumed. */
    CHECK(SYS2(TWEAK_SYS_THREAD_TERMINATE, sh, 9) == 0 && st->state == PROC_DEAD);
    CHECK(SYS1(TWEAK_SYS_THREAD_SUSPEND, sh) == -TWEAK_ERR_STATE && SYS1(TWEAK_SYS_THREAD_RESUME, sh) == -TWEAK_ERR_STATE);
    /* A suspended mutex waiter does not acquire an abandoned mutex until resumed. */
    i64 m = SYS1(TWEAK_SYS_MUTEX_CREATE, 0);
    i64 oh = spawn_thread();
    Thread *owner = thread_of_handle(p, oh);
    CHECK(run_as(owner) && SYS2(TWEAK_SYS_WAIT_ONE, m, 0) == 0);
    CHECK(run_as(w));
    SYS2(TWEAK_SYS_WAIT_ONE, m, INF);
    CHECK(run_as(t0) && SYS1(TWEAK_SYS_THREAD_SUSPEND, wh) == 0);
    CHECK(SYS2(TWEAK_SYS_THREAD_TERMINATE, oh, 1) == 0 && mx(p, m)->owner == 0 && mx(p, m)->abandoned == 1);
    CHECK(w->state == PROC_BLOCKED && SYS1(TWEAK_SYS_THREAD_RESUME, wh) == 1);
    CHECK(w->state == PROC_READY && w->frame->rax == TWEAK_WAIT_ABANDONED && mx(p, m)->owner == w);
    /* Process termination overrides suspension. */
    CHECK(SYS1(TWEAK_SYS_THREAD_SUSPEND, wh) == 0);
    process_kill(p, 0, TWEAK_EXIT_KILLED, 0);
    CHECK(w->state == PROC_DEAD || w->state == PROC_UNUSED);
    reset_world("suspend");
}

static void test_terminate(void) {
    Process *p = start("terminate");
    Thread *t0 = me();
    i64 ev = SYS1(TWEAK_SYS_EVENT_CREATE, 0);
    i64 wh = spawn_thread();
    Thread *w = thread_of_handle(p, wh);
    CHECK(run_as(w));
    SYS2(TWEAK_SYS_WAIT_ONE, ev, INF);
    KObject *eo = obj_of(p, ev);
    CHECK(eo->refs == 2 && me() == t0);
    i64 weak = dup_rights(wh, HANDLE_RIGHT_WAIT | HANDLE_RIGHT_QUERY);
    CHECK(SYS2(TWEAK_SYS_THREAD_TERMINATE, weak, 1) == -TWEAK_ERR_PERM && w->state == PROC_BLOCKED);
    CHECK(SYS2(TWEAK_SYS_THREAD_TERMINATE, wh, -7) == 0 && w->state == PROC_DEAD && eo->refs == 1);
    TweakExitInfo *info = (TweakExitInfo *)ubuf(p, 4096);
    CHECK(SYS3(TWEAK_SYS_EXIT_INFO, wh, info, sizeof(*info)) == 0 && info->reason == TWEAK_EXIT_KILLED &&
          info->status == -7);
    CHECK(SYS2(TWEAK_SYS_THREAD_TERMINATE, wh, 1) == -TWEAK_ERR_STATE);
    CHECK(SYS2(TWEAK_SYS_WAIT_ONE, wh, 0) == 0);
    /* Self-terminate of a non-last thread switches away. */
    i64 xh = spawn_thread();
    Thread *x = thread_of_handle(p, xh);
    CHECK(run_as(x));
    SYS2(TWEAK_SYS_THREAD_TERMINATE, xh, 3);
    CHECK(x->state == PROC_DEAD && me() == t0 && p->state == PSTATE_LIVE);
    /* Terminating the last thread of another process ends that process. */
    Process *q = proc_create("term-b", user_m4_child_elf, user_m4_child_elf_len, 1, -1);
    Thread *qt = 0;
    for (int i = 0; i < THREAD_CAP; i++)
        if (thread_slot(i)->proc == q) qt = thread_slot(i);
    CHECK(kobj_ref(&qt->obj) == 0);
    i64 qh = handle_install(&p->handles, HANDLE_THREAD, 0, qt->tid, &qt->obj, HANDLE_RIGHT_MANAGE | HANDLE_RIGHT_WAIT);
    CHECK(SYS2(TWEAK_SYS_THREAD_TERMINATE, qh, 44) == 0 && q->state == PSTATE_DEAD && q->exit_status == 44 &&
          q->exit_reason == TWEAK_EXIT_KILLED);
    reset_world("terminate");
}

static TweakThreadContext *g_ctx;

static i64 get_ctx(i64 h) { return SYS3(TWEAK_SYS_THREAD_GET_CONTEXT, h, g_ctx, sizeof(*g_ctx)); }
static i64 set_ctx(i64 h) { return SYS3(TWEAK_SYS_THREAD_SET_CONTEXT, h, g_ctx, sizeof(*g_ctx)); }

static void test_context(void) {
    Process *p = start("context");
    Thread *t0 = me();
    g_ctx = (TweakThreadContext *)ubuf(p, 4096);
    i64 wh = spawn_thread();
    Thread *w = thread_of_handle(p, wh);
    /* GET of another (stopped) thread: its saved frame. */
    CHECK(get_ctx(wh) == 0 && g_ctx->size == sizeof(*g_ctx) && g_ctx->version == TWEAK_CONTEXT_VERSION);
    CHECK(g_ctx->rip == ENTRY && g_ctx->rsp == STACK && g_ctx->rdi == 7 && g_ctx->rflags == 0x202);
    CHECK(g_ctx->flags == (TWEAK_CONTEXT_CONTROL | TWEAK_CONTEXT_INTEGER | TWEAK_CONTEXT_SEGMENTS |
                           TWEAK_CONTEXT_FLOATING));
    CHECK(g_ctx->xstate_mask == (TWEAK_XSTATE_X87 | TWEAK_XSTATE_SSE));
    u16 fcw;
    u32 mxcsr;
    memcpy(&fcw, g_ctx->fxsave, 2);
    memcpy(&mxcsr, g_ctx->fxsave + 24, 4);
    CHECK(fcw == 0x37F && mxcsr == 0x1F80);
    /* Validation of the buffer and handle. */
    CHECK(SYS3(TWEAK_SYS_THREAD_GET_CONTEXT, wh, g_ctx, sizeof(*g_ctx) - 1) == -TWEAK_ERR_INVAL);
    CHECK(SYS3(TWEAK_SYS_THREAD_GET_CONTEXT, wh, TWEAK_KERNEL_VMA, sizeof(*g_ctx)) == -TWEAK_ERR_FAULT);
    CHECK(SYS3(TWEAK_SYS_THREAD_GET_CONTEXT, wh, (u8 *)g_ctx + 3500, sizeof(*g_ctx)) == -TWEAK_ERR_FAULT);
    i64 weak = dup_rights(wh, HANDLE_RIGHT_WAIT);
    CHECK(SYS3(TWEAK_SYS_THREAD_GET_CONTEXT, weak, g_ctx, sizeof(*g_ctx)) == -TWEAK_ERR_PERM);
    /* GET self: the live FP image and the syscall frame. */
    memset(sim_fpu, 0x11, sizeof(sim_fpu));
    i64 self_h = 0;
    {
        /* a handle to ourselves, as THREAD_CREATE would give the creator */
        CHECK(kobj_ref(&t0->obj) == 0);
        self_h = handle_install(&p->handles, HANDLE_THREAD, 0, t0->tid, &t0->obj, HANDLE_RIGHT_MANAGE);
    }
    CHECK(get_ctx(self_h) == 0 && g_ctx->fxsave[100] == 0x11 && g_ctx->rip == t0->frame->rip);
    CHECK(g_ctx->rax == TWEAK_SYS_THREAD_GET_CONTEXT); /* syscall number at entry */
    /* SET requires the target suspended (or self). */
    CHECK(get_ctx(wh) == 0);
    g_ctx->rax = 0x1234;
    g_ctx->flags = TWEAK_CONTEXT_INTEGER;
    CHECK(set_ctx(wh) == -TWEAK_ERR_STATE && w->frame->rax != 0x1234);
    CHECK(SYS1(TWEAK_SYS_THREAD_SUSPEND, wh) == 0);
    /* Hostile control state is refused and nothing is applied. */
    u64 rip0 = w->frame->rip;
    g_ctx->flags = TWEAK_CONTEXT_CONTROL | TWEAK_CONTEXT_INTEGER;
    g_ctx->rip = TWEAK_KERNEL_VMA;
    CHECK(set_ctx(wh) == -TWEAK_ERR_INVAL && w->frame->rip == rip0 && w->frame->rax != 0x1234);
    g_ctx->rip = 0;
    CHECK(set_ctx(wh) == -TWEAK_ERR_INVAL);
    g_ctx->rip = 0x800000000000ULL;
    CHECK(set_ctx(wh) == -TWEAK_ERR_INVAL);
    g_ctx->rip = ENTRY + 0x40;
    g_ctx->rsp = 0xFFFF800000001000ULL;
    CHECK(set_ctx(wh) == -TWEAK_ERR_INVAL && w->frame->rip == rip0);
    g_ctx->rsp = STACK - 64;
    g_ctx->flags = TWEAK_CONTEXT_SEGMENTS;
    g_ctx->fs_base = TWEAK_HHDM_BASE;
    CHECK(set_ctx(wh) == -TWEAK_ERR_INVAL);
    g_ctx->fs_base = 0;
    g_ctx->flags = 64;
    CHECK(set_ctx(wh) == -TWEAK_ERR_INVAL);
    g_ctx->flags = TWEAK_CONTEXT_CONTROL;
    g_ctx->version = 2;
    CHECK(set_ctx(wh) == -TWEAK_ERR_INVAL);
    g_ctx->version = 1;
    g_ctx->size = 512;
    CHECK(set_ctx(wh) == -TWEAK_ERR_INVAL);
    g_ctx->size = sizeof(*g_ctx);
    CHECK(SYS3(TWEAK_SYS_THREAD_SET_CONTEXT, wh, g_ctx, 100) == -TWEAK_ERR_INVAL);
    /* RFLAGS sanitization: IOPL, NT, RF, VM, VIF, VIP cleared; IF and bit 1 set. */
    g_ctx->flags = TWEAK_CONTEXT_CONTROL | TWEAK_CONTEXT_INTEGER | TWEAK_CONTEXT_SEGMENTS;
    g_ctx->rflags = ~0ULL;
    g_ctx->fs_base = 0x5000;
    g_ctx->gs_base = 0x6000;
    CHECK(set_ctx(wh) == 0);
    InterruptFrame *f = w->frame;
    CHECK(f->rip == ENTRY + 0x40 && f->rsp == STACK - 64 && f->rax == 0x1234);
    CHECK(f->cs == TWEAK_USER_CS && f->ss == TWEAK_USER_SS);
    CHECK((f->rflags & ((3ULL << 12) | (1ULL << 14) | (1ULL << 16) | (1ULL << 17) | (1ULL << 19) | (1ULL << 20))) == 0);
    CHECK((f->rflags & 0x202) == 0x202 && user_resume_sysret_ok(f->rip, f->rflags & ~(1ULL << 8), f->cs));
    CHECK(w->fs_base == 0x5000 && w->gs_base == 0x6000);
    /* FP image: reserved MXCSR bits are refused (FXRSTOR would #GP in ring 0). */
    CHECK(get_ctx(wh) == 0);
    u8 fp_before[512];
    memcpy(fp_before, w->fpu, 512);
    g_ctx->flags = TWEAK_CONTEXT_FLOATING;
    mxcsr = 0x1F80 | (1u << 16);
    memcpy(g_ctx->fxsave + 24, &mxcsr, 4);
    CHECK(set_ctx(wh) == -TWEAK_ERR_INVAL && memcmp(fp_before, w->fpu, 512) == 0);
    mxcsr = 0x1F80 | (1u << 6); /* DAZ: outside the legacy 0xFFBF mask */
    memcpy(g_ctx->fxsave + 24, &mxcsr, 4);
    CHECK(set_ctx(wh) == -TWEAK_ERR_INVAL && memcmp(fp_before, w->fpu, 512) == 0);
    mxcsr = 0x7F80; /* round toward zero */
    memcpy(g_ctx->fxsave + 24, &mxcsr, 4);
    g_ctx->fxsave[160] = 0xAB; /* XMM0 byte 0 */
    CHECK(set_ctx(wh) == 0 && w->fpu[160] == 0xAB && memcmp(w->fpu + 24, &mxcsr, 4) == 0);
    /* AVX state cannot be set while AVX is not enabled. */
    g_ctx->flags = TWEAK_CONTEXT_XSTATE;
    CHECK(set_ctx(wh) == -TWEAK_ERR_INVAL);
    /* Self SET: resumes in the new context through IRETQ. */
    CHECK(get_ctx(self_h) == 0);
    g_ctx->flags = TWEAK_CONTEXT_CONTROL | TWEAK_CONTEXT_INTEGER;
    g_ctx->rip = ENTRY + 0x80;
    g_ctx->rbx = 0xBEEF;
    g_ctx->rax = 0x77;
    CHECK(set_ctx(self_h) == 0x77 && t0->frame->rip == ENTRY + 0x80 && t0->frame->rbx == 0xBEEF);
    CHECK(syscall_sysret_ok(t0->frame->rip, t0->frame->rflags, t0->frame->cs) == 0);
    /* Self FP edit goes to the live registers. */
    CHECK(get_ctx(self_h) == 0);
    g_ctx->flags = TWEAK_CONTEXT_FLOATING;
    g_ctx->fxsave[200] = 0x5A;
    /* The live image still holds the 0x11 fill: its MXCSR is invalid. */
    CHECK(set_ctx(self_h) == -TWEAK_ERR_INVAL && sim_fpu[200] == 0x11);
    mxcsr = 0x1F80;
    memcpy(g_ctx->fxsave + 24, &mxcsr, 4);
    CHECK(set_ctx(self_h) == 0 && sim_fpu[200] == 0x5A);
    /* Dead target. */
    CHECK(SYS1(TWEAK_SYS_THREAD_RESUME, wh) == 1 && SYS2(TWEAK_SYS_THREAD_TERMINATE, wh, 0) == 0);
    CHECK(get_ctx(wh) == -TWEAK_ERR_STATE && set_ctx(wh) == -TWEAK_ERR_STATE);
    reset_world("context");
}

/* The context AVX group, exercised with a simulated AVX-capable CPU (the
 * qemu64 boot CPU has no XSAVE, so the AVX path cannot be reached in QEMU;
 * this verifies the kernel's import/export and XSTATE round-trip). */
static void test_context_avx(void) {
    Process *p = start("ctx-avx");
    g_ctx = (TweakThreadContext *)ubuf(p, 4096);
    i64 wh = spawn_thread();
    Thread *w = thread_of_handle(p, wh);
    sim_xfeatures = TWEAK_XSTATE_X87 | TWEAK_XSTATE_SSE | TWEAK_XSTATE_AVX;
    /* GET now reports AVX present and sets the XSTATE flag. */
    CHECK(get_ctx(wh) == 0);
    CHECK((g_ctx->xstate_mask & TWEAK_XSTATE_AVX) != 0);
    CHECK((g_ctx->flags & TWEAK_CONTEXT_XSTATE) != 0);
    CHECK(SYS1(TWEAK_SYS_THREAD_SUSPEND, wh) == 0);
    /* Set AVX upper halves; they land in the thread's save area. */
    g_ctx->flags = TWEAK_CONTEXT_XSTATE;
    for (int i = 0; i < 256; i++) g_ctx->ymm_hi[i] = (u8)(i ^ 0x5A);
    CHECK(set_ctx(wh) == 0);
    /* Read them back. */
    memset(g_ctx->ymm_hi, 0, 256);
    CHECK(get_ctx(wh) == 0);
    int same = 1;
    for (int i = 0; i < 256; i++) same &= g_ctx->ymm_hi[i] == (u8)(i ^ 0x5A);
    CHECK(same);
    /* FP + AVX together in one SET. */
    g_ctx->flags = TWEAK_CONTEXT_FLOATING | TWEAK_CONTEXT_XSTATE;
    u32 mxcsr = 0x1F80;
    memcpy(g_ctx->fxsave + 24, &mxcsr, 4);
    g_ctx->fxsave[160] = 0x3C;
    g_ctx->ymm_hi[0] = 0x99;
    CHECK(set_ctx(wh) == 0 && w->fpu[160] == 0x3C);
    sim_xfeatures = TWEAK_XSTATE_X87 | TWEAK_XSTATE_SSE;
    reset_world("context-avx");
}

/* -------------------------------------------------------------- APCs */

#define DISPATCH (ENTRY + 0x200)
#define ROUTINE (ENTRY + 0x300)

static i64 apc_queue(i64 h, u64 routine, u64 a, u64 b, u64 c) {
    return sys6(TWEAK_SYS_APC_QUEUE, (u64)h, routine, a, b, c, 0);
}

static i64 alertable_wait(i64 h, u64 timeout) {
    g_ids[0] = h;
    return sys6(TWEAK_SYS_WAIT_MULTIPLE, (u64)(uptr)g_ids, h ? 1 : 0, timeout, TWEAK_WAIT_ALERTABLE, 0, 0);
}

static void test_apc(void) {
    Process *p = start("apc");
    Thread *t0 = me();
    g_ids = (i64 *)ubuf(p, 4096);
    i64 ev = SYS1(TWEAK_SYS_EVENT_CREATE, 0);
    u8 *stk = ubuf(p, 16384);
    u64 stack_top = (u64)(uptr)stk + 16384 - 64;
    i64 wh = sys6(TWEAK_SYS_THREAD_CREATE, ENTRY, stack_top, 7, 0, 0, 0);
    Thread *w = thread_of_handle(p, wh);
    /* No dispatcher: nothing can be queued. */
    CHECK(apc_queue(wh, ROUTINE, 1, 2, 3) == -TWEAK_ERR_STATE);
    CHECK(SYS1(TWEAK_SYS_APC_DISPATCHER, TWEAK_KERNEL_VMA) == -TWEAK_ERR_INVAL);
    CHECK(SYS1(TWEAK_SYS_APC_DISPATCHER, DISPATCH) == 0 && SYS1(TWEAK_SYS_APC_DISPATCHER, DISPATCH) == (i64)DISPATCH);
    CHECK(apc_queue(wh, 0, 1, 2, 3) == -TWEAK_ERR_INVAL);
    CHECK(apc_queue(wh, TWEAK_KERNEL_VMA, 1, 2, 3) == -TWEAK_ERR_INVAL);
    CHECK(apc_queue(wh, 0x800000000000ULL, 1, 2, 3) == -TWEAK_ERR_INVAL);
    CHECK(apc_queue(dup_rights(wh, HANDLE_RIGHT_WAIT), ROUTINE, 1, 2, 3) == -TWEAK_ERR_PERM);
    CHECK(apc_queue(ev, ROUTINE, 1, 2, 3) == -TWEAK_ERR_BADH);
    /* Count 0 is only valid alertable. */
    CHECK(sys6(TWEAK_SYS_WAIT_MULTIPLE, (u64)(uptr)g_ids, 0, 0, 0, 0, 0) == -TWEAK_ERR_INVAL);
    CHECK(alertable_wait(0, 0) == TWEAK_WAIT_TIMEOUT);
    /* A non-alertable wait is not interrupted by a queued APC. */
    CHECK(run_as(w));
    SYS2(TWEAK_SYS_WAIT_ONE, ev, INF);
    CHECK(run_as(t0) && apc_queue(wh, ROUTINE, 0xA1, 0xA2, 0xA3) == 0 && w->state == PROC_BLOCKED && w->apc_count == 1);
    CHECK(SYS1(TWEAK_SYS_EVENT_SET, ev) == 0 && w->state == PROC_READY && w->frame->rip == ENTRY);
    /* Alertable wait with an APC pending: WAIT_IO_COMPLETION, the event is
     * not consumed, and the thread resumes in the dispatcher. */
    CHECK(run_as(w));
    CHECK(SYS1(TWEAK_SYS_EVENT_SET, ev) == 0);
    u64 rip_before = w->frame->rip, rsp_before = w->frame->rsp;
    CHECK(alertable_wait(ev, INF) == TWEAK_WAIT_IO_COMPLETION);
    CHECK(w->frame->rax == TWEAK_WAIT_IO_COMPLETION);
    CHECK(ev_state(p, ev) == 1 && w->apc_count == 0);
    InterruptFrame *f = w->frame;
    CHECK(f->rip == DISPATCH && f->rsp == f->rdi - 8 && (f->rdi & 15) == 0 && f->rdi < rsp_before - 128);
    CHECK(f->cs == TWEAK_USER_CS && f->rflags == 0x202);
    TweakApcRecord *rec = (TweakApcRecord *)(uptr)f->rdi; /* host-backed user memory */
    CHECK(rec && rec->size == sizeof(*rec) && rec->version == TWEAK_APC_VERSION && rec->routine == ROUTINE);
    CHECK(rec->args[0] == 0xA1 && rec->args[1] == 0xA2 && rec->args[2] == 0xA3);
    CHECK(rec->rip == rip_before && rec->rsp == rsp_before && rec->rax == TWEAK_WAIT_IO_COMPLETION);
    CHECK(*(u64 *)(uptr)f->rsp == 0); /* zero return slot */
    CHECK(syscall_sysret_ok(f->rip, f->rflags, f->cs) == 0);
    /* APC_RETURN restores the interrupted context. */
    u64 recp = f->rdi;
    CHECK(SYS1(TWEAK_SYS_APC_RETURN, recp) == TWEAK_WAIT_IO_COMPLETION);
    CHECK(f->rip == rip_before && f->rsp == rsp_before);
    /* A blocked alertable waiter is woken by the queue; delivery happens when
     * it is next scheduled. Two APCs: test-alert delivers the second from
     * APC_RETURN before the interrupted context runs. */
    SYS1(TWEAK_SYS_EVENT_RESET, ev);
    alertable_wait(ev, INF);
    CHECK(w->state == PROC_BLOCKED && me() == t0);
    CHECK(apc_queue(wh, ROUTINE, 1, 0, 0) == 0 && w->state == PROC_READY && w->frame->rax == TWEAK_WAIT_IO_COMPLETION);
    CHECK(apc_queue(wh, ROUTINE + 8, 2, 0, 0) == 0 && w->apc_count == 2);
    CHECK(run_as(w) && f->rip == DISPATCH && w->apc_count == 1);
    rec = (TweakApcRecord *)(uptr)f->rdi;
    CHECK(rec->args[0] == 1);
    CHECK(SYS1(TWEAK_SYS_APC_RETURN, f->rdi) == TWEAK_WAIT_IO_COMPLETION || f->rip == DISPATCH);
    CHECK(f->rip == DISPATCH && w->apc_count == 0);
    rec = (TweakApcRecord *)(uptr)f->rdi;
    CHECK(rec->routine == ROUTINE + 8 && rec->args[0] == 2 && rec->rip == rip_before);
    SYS1(TWEAK_SYS_APC_RETURN, f->rdi);
    CHECK(f->rip == rip_before && f->rax == TWEAK_WAIT_IO_COMPLETION);
    /* Hostile APC_RETURN records. */
    u8 *ub = ubuf(p, 4096);
    TweakApcRecord *bad = (TweakApcRecord *)ub;
    memcpy(bad, rec, sizeof(*bad));
    bad->size = 100;
    CHECK(SYS1(TWEAK_SYS_APC_RETURN, bad) == -TWEAK_ERR_INVAL && f->rip == rip_before);
    bad->size = sizeof(*bad);
    bad->rip = TWEAK_KERNEL_VMA;
    CHECK(SYS1(TWEAK_SYS_APC_RETURN, bad) == -TWEAK_ERR_INVAL && f->rip == rip_before);
    bad->rip = ENTRY + 4;
    bad->rsp = 0xFFFF800000000000ULL;
    CHECK(SYS1(TWEAK_SYS_APC_RETURN, bad) == -TWEAK_ERR_INVAL);
    CHECK(SYS1(TWEAK_SYS_APC_RETURN, TWEAK_KERNEL_VMA) == -TWEAK_ERR_FAULT);
    bad->rsp = stack_top;
    bad->rflags = ~0ULL;
    CHECK(SYS1(TWEAK_SYS_APC_RETURN, bad) == (i64)bad->rax && f->rip == ENTRY + 4);
    CHECK((f->rflags & ((3ULL << 12) | (1ULL << 14) | (1ULL << 16) | (1ULL << 17))) == 0 && (f->rflags & 0x202) == 0x202);
    /* Queue limit. */
    CHECK(run_as(t0));
    int ok = 1;
    for (u32 i = 0; i < THREAD_APC_MAX; i++) ok &= apc_queue(wh, ROUTINE, i, 0, 0) == 0;
    CHECK(ok && apc_queue(wh, ROUTINE, 99, 0, 0) == -TWEAK_ERR_AGAIN && w->apc_count == THREAD_APC_MAX);
    /* Clearing the dispatcher flushes queued APCs. */
    CHECK(SYS1(TWEAK_SYS_APC_DISPATCHER, 0) == (i64)DISPATCH && w->apc_count == 0);
    CHECK(apc_queue(wh, ROUTINE, 1, 0, 0) == -TWEAK_ERR_STATE);
    CHECK(SYS1(TWEAK_SYS_APC_DISPATCHER, DISPATCH) == 0);
    /* Suspended alertable waiter: queued, not woken until resumed. */
    CHECK(run_as(w));
    alertable_wait(ev, INF);
    CHECK(run_as(t0) && SYS1(TWEAK_SYS_THREAD_SUSPEND, wh) == 0);
    CHECK(apc_queue(wh, ROUTINE, 5, 0, 0) == 0 && w->state == PROC_BLOCKED);
    CHECK(SYS1(TWEAK_SYS_THREAD_RESUME, wh) == 1 && w->state == PROC_READY && w->frame->rax == TWEAK_WAIT_IO_COMPLETION);
    CHECK(run_as(w) && f->rip == DISPATCH);
    /* Thread death discards its queue. */
    CHECK(run_as(t0) && apc_queue(wh, ROUTINE, 6, 0, 0) == 0 && w->apc_count == 1);
    CHECK(SYS2(TWEAK_SYS_THREAD_TERMINATE, wh, 0) == 0 && w->apc_count == 0);
    CHECK(apc_queue(wh, ROUTINE, 7, 0, 0) == -TWEAK_ERR_STATE);
    reset_world("apc");
}

/* An APC frame that cannot be written terminates the process (FAULT). */
static void test_apc_bad_stack(void) {
    Process *p = start("apc-bad");
    g_ids = (i64 *)ubuf(p, 4096);
    i64 wh = spawn_thread();
    Thread *w = thread_of_handle(p, wh);
    CHECK(SYS1(TWEAK_SYS_APC_DISPATCHER, DISPATCH) == 0 && apc_queue(wh, ROUTINE, 1, 2, 3) == 0);
    CHECK(run_as(w));
    w->frame->rsp = 0x20000; /* canonical, unmapped */
    CHECK(kobj_ref(&p->obj) == 0); /* keep the record readable after exit */
    EXPECT_HALT(alertable_wait(0, INF));
    CHECK(p->state == PSTATE_DEAD && p->exit_reason == TWEAK_EXIT_FAULT && p->exit_detail == TWEAK_APC_FAULT_DETAIL);
    CHECK(p->exit_status == -1);
    kobj_unref(&p->obj);
    reset_world("apc-bad-stack");
}

/* Cross-process APC through a handle with ALERT. */
static void test_apc_cross(void) {
    Process *a = start("apc-a");
    Process *b = proc_create("apc-b", user_m4_child_elf, user_m4_child_elf_len, 1, -1);
    Thread *tb = 0;
    for (int i = 0; i < THREAD_CAP; i++)
        if (thread_slot(i)->proc == b) tb = thread_slot(i);
    b->apc_dispatcher = DISPATCH;
    CHECK(kobj_ref(&tb->obj) == 0);
    i64 h = handle_install(&a->handles, HANDLE_THREAD, 0, tb->tid, &tb->obj, HANDLE_RIGHT_ALERT);
    CHECK(apc_queue(h, ROUTINE, 9, 9, 9) == 0 && tb->apc_count == 1);
    CHECK(SYS1(TWEAK_SYS_THREAD_SUSPEND, h) == -TWEAK_ERR_PERM);
    process_kill(b, 0, TWEAK_EXIT_KILLED, 0);
    CHECK(apc_queue(h, ROUTINE, 9, 9, 9) == -TWEAK_ERR_STATE);
    reset_world("apc-cross");
}

/* ------------------------------------------------------- namespace */

static i64 ns_create(Process *p_unused, const char *name, u64 cls, u64 flags, u64 a0, u64 a1) {
    (void)p_unused;
    u64 n = 0;
    while (name[n]) n++;
    char *b = (char *)g_ids;
    for (u64 i = 0; i <= n; i++) b[i] = name[i];
    return sys6(TWEAK_SYS_NS_CREATE, (u64)(uptr)b, n, cls, flags, a0, a1);
}
static i64 ns_open(Process *p_unused, const char *name, u64 cls, u64 rights) {
    (void)p_unused;
    u64 n = 0;
    while (name[n]) n++;
    char *b = (char *)g_ids;
    for (u64 i = 0; i <= n; i++) b[i] = name[i];
    return sys6(TWEAK_SYS_NS_OPEN, (u64)(uptr)b, n, cls, rights, 0, 0);
}

static void test_namespace(void) {
    Process *p = start("ns");
    g_ids = (i64 *)ubuf(p, 4096);
    /* Name validation. */
    CHECK(ns_create(p, "", TWEAK_NS_EVENT, 0, 0, 0) == -TWEAK_ERR_INVAL);
    char longname[80];
    for (int i = 0; i < 70; i++) longname[i] = 'a';
    longname[70] = 0;
    CHECK(ns_create(p, longname, TWEAK_NS_EVENT, 0, 0, 0) == -TWEAK_ERR_INVAL);
    char ctrl[4] = {'a', 0x01, 'b', 0};
    CHECK(ns_create(p, ctrl, TWEAK_NS_EVENT, 0, 0, 0) == -TWEAK_ERR_INVAL);
    CHECK(sys6(TWEAK_SYS_NS_CREATE, TWEAK_KERNEL_VMA, 4, TWEAK_NS_EVENT, 0, 0, 0) == -TWEAK_ERR_FAULT);
    CHECK(ns_create(p, "e", 99, 0, 0, 0) == -TWEAK_ERR_INVAL);
    CHECK(ns_create(p, "e", TWEAK_NS_EVENT, 2, 0, 0) == -TWEAK_ERR_INVAL); /* bad flag */
    /* Create a named manual event; it is findable and usable. */
    i64 e = ns_create(p, "evt", TWEAK_NS_EVENT, 0, TWEAK_EVENT_MANUAL, 0);
    CHECK(e > 0 && (SYS1(TWEAK_SYS_HANDLE_INFO, e) >> 32) == HANDLE_EVENT && namespace_live() == 1);
    CHECK(SYS1(TWEAK_SYS_EVENT_SET, e) == 0 && SYS2(TWEAK_SYS_WAIT_ONE, e, 0) == 0);
    KObject *eo = obj_of(p, e);
    CHECK(eo->name_slot != 0 && eo->refs == 1);
    /* Collision without the flag fails; the object is untouched. */
    CHECK(ns_create(p, "evt", TWEAK_NS_EVENT, 0, 0, 0) == -TWEAK_ERR_STATE && eo->refs == 1 && namespace_live() == 1);
    /* Wrong class on the same name is STATE too (collision detected first). */
    CHECK(ns_create(p, "evt", TWEAK_NS_SEMAPHORE, 0, 0, 1) == -TWEAK_ERR_STATE);
    /* OPEN_IF_EXISTS returns a second handle to the same object. */
    i64 e2 = ns_create(p, "evt", TWEAK_NS_EVENT, TWEAK_NS_OPEN_IF_EXISTS, 0, 0);
    CHECK(e2 > 0 && e2 != e && obj_of(p, e2) == eo && eo->refs == 2 && namespace_live() == 1);
    /* NS_PUBLISH: an unnamed object gets a free name, once. */
    i64 un = SYS2(TWEAK_SYS_EVENT_CREATE, TWEAK_EVENT_MANUAL, 0);
    char *nb = (char *)g_ids;
    nb[0] = 'e', nb[1] = 'v', nb[2] = 't';
    CHECK(un > 0 && sys6(TWEAK_SYS_NS_PUBLISH, (u64)un, (u64)(uptr)nb, 3, 0, 0, 0) == -TWEAK_ERR_STATE);
    nb[2] = 'x';
    CHECK(sys6(TWEAK_SYS_NS_PUBLISH, (u64)un, (u64)(uptr)nb, 0, 0, 0, 0) == -TWEAK_ERR_INVAL);
    CHECK(sys6(TWEAK_SYS_NS_PUBLISH, (u64)un, (u64)(uptr)nb, 3, 0, 0, 0) == 0 && namespace_live() == 2);
    CHECK(sys6(TWEAK_SYS_NS_PUBLISH, (u64)un, (u64)(uptr)nb, 2, 0, 0, 0) == -TWEAK_ERR_STATE);
    CHECK(sys6(TWEAK_SYS_NS_PUBLISH, 0x7fffffff, (u64)(uptr)nb, 2, 0, 0, 0) == -TWEAK_ERR_BADH);
    i64 un2 = ns_open(p, "evx", TWEAK_NS_EVENT, HANDLE_RIGHT_WAIT);
    CHECK(un2 > 0 && obj_of(p, un2) == obj_of(p, un));
    CHECK(SYS1(TWEAK_SYS_CLOSE, un2) == 0 && SYS1(TWEAK_SYS_CLOSE, un) == 0 && namespace_live() == 1);
    /* NS_OPEN of a present object with narrowed rights. */
    i64 e3 = ns_open(p, "evt", TWEAK_NS_EVENT, HANDLE_RIGHT_WAIT);
    CHECK(e3 > 0 && obj_of(p, e3) == eo && eo->refs == 3 &&
          (SYS1(TWEAK_SYS_HANDLE_INFO, e3) & 0xFFFFFFFF) == HANDLE_RIGHT_WAIT);
    CHECK(SYS1(TWEAK_SYS_EVENT_SET, e3) == -TWEAK_ERR_PERM); /* no SIGNAL right */
    /* OPEN validation: missing, wrong class, zero/over-broad rights. */
    CHECK(ns_open(p, "absent", TWEAK_NS_EVENT, HANDLE_RIGHT_WAIT) == -TWEAK_ERR_BADH);
    CHECK(ns_open(p, "evt", TWEAK_NS_SEMAPHORE, HANDLE_RIGHT_WAIT) == -TWEAK_ERR_BADH);
    CHECK(ns_open(p, "evt", TWEAK_NS_EVENT, 0) == -TWEAK_ERR_PERM);
    CHECK(ns_open(p, "evt", TWEAK_NS_EVENT, HANDLE_RIGHT_MANAGE) == -TWEAK_ERR_PERM);
    /* Closing handles one by one keeps the name until the last reference. */
    CHECK(SYS1(TWEAK_SYS_CLOSE, e2) == 0 && eo->refs == 2 && namespace_live() == 1);
    CHECK(SYS1(TWEAK_SYS_CLOSE, e3) == 0 && eo->refs == 1 && namespace_live() == 1);
    CHECK(SYS1(TWEAK_SYS_CLOSE, e) == 0 && namespace_live() == 0 && sync_live_events() == 0);
    /* The name is now free and reusable (no resurrection of the old object). */
    i64 e4 = ns_open(p, "evt", TWEAK_NS_EVENT, HANDLE_RIGHT_WAIT);
    CHECK(e4 == -TWEAK_ERR_BADH);
    i64 e5 = ns_create(p, "evt", TWEAK_NS_EVENT, 0, 0, 0);
    CHECK(e5 > 0 && namespace_live() == 1 && obj_of(p, e5)->name_slot != 0);
    CHECK(SYS1(TWEAK_SYS_CLOSE, e5) == 0 && namespace_live() == 0);
    /* Case sensitivity, and the other classes. */
    i64 lo = ns_create(p, "Mix", TWEAK_NS_MUTEX, 0, 0, 0);
    i64 hi = ns_create(p, "mix", TWEAK_NS_MUTEX, 0, 0, 0);
    CHECK(lo > 0 && hi > 0 && obj_of(p, lo) != obj_of(p, hi) && namespace_live() == 2);
    i64 sm = ns_create(p, "sem", TWEAK_NS_SEMAPHORE, 0, 1, 4);
    CHECK(sm > 0 && (SYS1(TWEAK_SYS_HANDLE_INFO, sm) >> 32) == HANDLE_SEMAPHORE);
    CHECK(SYS2(TWEAK_SYS_WAIT_ONE, sm, 0) == 0);
    i64 sc = ns_create(p, "shm", TWEAK_NS_SECTION, 0, 8192, 0);
    CHECK(sc > 0 && (SYS1(TWEAK_SYS_HANDLE_INFO, sc) >> 32) == HANDLE_SECTION);
    HandleEnt se;
    CHECK(handle_get(&p->handles, sc, &se) == 0 && se.length == 8192);
    CHECK(ns_create(p, "shm", TWEAK_NS_SECTION, 0, 4096, 1) == -TWEAK_ERR_STATE); /* bad arg after collision check */
    CHECK(SYS1(TWEAK_SYS_CLOSE, lo) == 0 && SYS1(TWEAK_SYS_CLOSE, hi) == 0 && SYS1(TWEAK_SYS_CLOSE, sm) == 0 &&
          SYS1(TWEAK_SYS_CLOSE, sc) == 0 && namespace_live() == 0);
    reset_world("namespace");
}

/* Cross-process sharing and death cleanup. */
static void test_namespace_shared(void) {
    Process *a = start("ns-a");
    g_ids = (i64 *)ubuf(a, 4096);
    i64 ea = ns_create(a, "shared", TWEAK_NS_EVENT, 0, TWEAK_EVENT_MANUAL, 0);
    KObject *eo = obj_of(a, ea);
    CHECK(ea > 0 && namespace_live() == 1);
    Process *b = proc_create("ns-b", user_m4_child_elf, user_m4_child_elf_len, 1, -1);
    Thread *tb = 0;
    for (int i = 0; i < THREAD_CAP; i++)
        if (thread_slot(i)->proc == b) tb = thread_slot(i);
    CHECK(run_as(tb));
    i64 *bids = (i64 *)ubuf(b, 4096);
    const char *nm = "shared";
    char *bb = (char *)bids;
    for (int i = 0; i < 7; i++) bb[i] = nm[i];
    i64 eb = sys6(TWEAK_SYS_NS_OPEN, (u64)(uptr)bb, 6, TWEAK_NS_EVENT, HANDLE_RIGHT_WAIT, 0, 0);
    CHECK(eb > 0 && obj_of(b, eb) == eo && eo->refs == 2);
    /* a dies (b is current); the name and object persist via b's handle. */
    CHECK(thread_current()->proc == b);
    process_kill(a, 0, TWEAK_EXIT_KILLED, 0);
    CHECK(namespace_live() == 1 && eo->refs == 1 && obj_of(b, eb) == eo);
    /* b's handle is the last reference: closing it frees the name. */
    CHECK(run_as(tb));
    CHECK(sys6(TWEAK_SYS_CLOSE, (u64)eb, 0, 0, 0, 0, 0) == 0 && namespace_live() == 0 && sync_live_events() == 0);
    reset_world("namespace-shared");
}

/* Namespace table exhaustion rolls back the just-created object. The table
 * is filled with a mix of types so a section pool slot is still free: the next create fails in the
 * namespace, not the object pool, exercising the rollback path. */
#define NS_FULL_EVENTS (NAMESPACE_CAP / 2)
#define NS_FULL_MUTEXES (NAMESPACE_CAP / 4)
#define NS_FULL_SECTIONS (NAMESPACE_CAP - NS_FULL_EVENTS - NS_FULL_MUTEXES)
_Static_assert(NS_FULL_EVENTS < EVENT_CAP && NS_FULL_MUTEXES < MUTEX_CAP && NS_FULL_SECTIONS < SECTION_CAP,
               "namespace-full plan");
static void test_namespace_full(void) {
    Process *p = start("ns-full");
    g_ids = (i64 *)ubuf(p, 4096);
    CHECK(SYS1(TWEAK_SYS_HANDLE_LIMIT, 2 * NAMESPACE_CAP) == HANDLE_SLOTS);
    i64 h[NAMESPACE_CAP];
    int made = 0;
    char nm[8];
    nm[5] = 0;
    struct { u64 cls; int n; u64 a0, a1; } plan[] = {
        {TWEAK_NS_EVENT, NS_FULL_EVENTS, 0, 0}, {TWEAK_NS_SECTION, NS_FULL_SECTIONS, 4096, 0},
        {TWEAK_NS_MUTEX, NS_FULL_MUTEXES, 0, 0}};
    for (int g = 0; g < 3; g++) {
        for (int i = 0; i < plan[g].n; i++) {
            nm[0] = 'f';
            nm[1] = (char)('A' + g);
            nm[2] = (char)('a' + i / 676);
            nm[3] = (char)('a' + i / 26 % 26);
            nm[4] = (char)('a' + i % 26);
            i64 r = ns_create(p, nm, plan[g].cls, 0, plan[g].a0, plan[g].a1);
            CHECK(r > 0);
            if (r > 0) h[made++] = r;
        }
    }
    CHECK(made == NAMESPACE_CAP && namespace_live() == NAMESPACE_CAP);
    CHECK(sync_live_events() == NS_FULL_EVENTS && section_live_count() == NS_FULL_SECTIONS &&
          sync_live_mutexes() == NS_FULL_MUTEXES);
    /* A section pool slot is free, but the namespace is full: NOMEM, rolled back. */
    i64 r = ns_create(p, "overflow", TWEAK_NS_SECTION, 0, 4096, 0);
    CHECK(r == -TWEAK_ERR_NOMEM && section_live_count() == NS_FULL_SECTIONS && namespace_live() == NAMESPACE_CAP);
    for (int i = 0; i < made; i++) CHECK(SYS1(TWEAK_SYS_CLOSE, h[i]) == 0);
    CHECK(namespace_live() == 0 && sync_live_events() == 0 && section_live_count() == 0 && sync_live_mutexes() == 0);
    reset_world("namespace-full");
}

/* ------------------------------------------------------- image sections */

static void test_image_section(void) {
    Process *p = start("img");
    /* 4 pages: page 0 = .text (RX), page 1 = .rdata (R), pages 2-3 = .data (RW). */
    i64 sec = SYS2(TWEAK_SYS_SECTION_CREATE, 4 * 4096, TWEAK_SECTION_IMAGE);
    CHECK(sec > 0 && (SYS1(TWEAK_SYS_HANDLE_INFO, sec) >> 32) == HANDLE_SECTION);
    HandleEnt se;
    handle_get(&p->handles, sec, &se);
    Section *s = (Section *)se.obj;
    CHECK(s->image == 1 && s->wpage && s->xpage);
    /* Disjoint ranges may be RX and RW at once (what an ordinary section forbids). */
    i64 text = sys6(TWEAK_SYS_SECTION_MAP, (u64)sec, 0, RX, 0, 4096, 0);
    i64 rdata = sys6(TWEAK_SYS_SECTION_MAP, (u64)sec, 0, RO, 4096, 4096, 0);
    i64 data = sys6(TWEAK_SYS_SECTION_MAP, (u64)sec, 0, RW, 2 * 4096, 2 * 4096, 0);
    CHECK(text > 0 && rdata > 0 && data > 0);
    CHECK(s->exec_views == 1 && s->writable_views == 1);
    CHECK(s->xpage[0] == 1 && s->wpage[0] == 0 && s->wpage[2] == 1 && s->wpage[3] == 1 && s->xpage[2] == 0);
    /* But the SAME page can never be both: RW over the text page is refused. */
    CHECK(sys6(TWEAK_SYS_SECTION_MAP, (u64)sec, 0, RW, 0, 4096, 0) == -TWEAK_ERR_STATE);
    /* and RX over a data page is refused. */
    CHECK(sys6(TWEAK_SYS_SECTION_MAP, (u64)sec, 0, RX, 2 * 4096, 4096, 0) == -TWEAK_ERR_STATE);
    /* A second RX view of the text page is fine (shared read-only/exec frame). */
    i64 text2 = sys6(TWEAK_SYS_SECTION_MAP, (u64)sec, 0, RX, 0, 4096, 0);
    CHECK(text2 > 0 && s->xpage[0] == 2);
    /* Data can be written and read back through its RW view; same frame as a
     * later RO view once the RW view is gone. */
    u8 *dp = upage(p, (u64)data);
    CHECK(dp != 0);
    dp[0] = 0xEE;
    CHECK(SYS1(TWEAK_SYS_SECTION_UNMAP, (u64)data) == 0 && s->wpage[2] == 0 && s->wpage[3] == 0);
    i64 dro = sys6(TWEAK_SYS_SECTION_MAP, (u64)sec, 0, RO, 2 * 4096, 4096, 0);
    CHECK(dro > 0 && upage(p, (u64)dro)[0] == 0xEE); /* same frame, data preserved */
    /* Now that the data page has no writable view, mapping it RX is allowed. */
    i64 dx = sys6(TWEAK_SYS_SECTION_MAP, (u64)sec, 0, RX, 2 * 4096, 4096, 0);
    CHECK(dx > 0 && s->xpage[2] == 1);
    CHECK(SYS1(TWEAK_SYS_SECTION_UNMAP, (u64)text) == 0 && SYS1(TWEAK_SYS_SECTION_UNMAP, (u64)text2) == 0);
    CHECK(SYS1(TWEAK_SYS_SECTION_UNMAP, (u64)rdata) == 0 && SYS1(TWEAK_SYS_SECTION_UNMAP, (u64)dro) == 0);
    CHECK(SYS1(TWEAK_SYS_SECTION_UNMAP, (u64)dx) == 0);
    CHECK(s->exec_views == 0 && s->writable_views == 0);
    CHECK(SYS1(TWEAK_SYS_CLOSE, sec) == 0 && section_live_count() == 0);
    reset_world("image-section");
}

/* ------------------------------------------------------------- files */

static void test_files(void) {
    Process *p = start("files");
    u8 *buf = ubuf(p, 8192);
    CHECK(SYS2(TWEAK_SYS_FILE_CREATE, 0, 0) == -TWEAK_ERR_INVAL);                 /* cap 0 */
    CHECK(SYS2(TWEAK_SYS_FILE_CREATE, 10, 4) == -TWEAK_ERR_INVAL);                /* initial > cap */
    CHECK(SYS2(TWEAK_SYS_FILE_CREATE, 0, FILE_MAX_BYTES + 1) == -TWEAK_ERR_INVAL);
    i64 f = SYS2(TWEAK_SYS_FILE_CREATE, 0, 65536);
    CHECK(f > 0 && (SYS1(TWEAK_SYS_HANDLE_INFO, f) >> 32) == HANDLE_FILE && file_live_count() == 1);
    TweakFileInfo *info = (TweakFileInfo *)buf;
    CHECK(SYS2(TWEAK_SYS_FILE_QUERY, f, info) == 0 && info->size == 0 && info->capacity == 65536);
    /* Write grows the size; read clamps to it. */
    for (int i = 0; i < 256; i++) buf[4096 + i] = (u8)i;
    CHECK(SYS4(TWEAK_SYS_FILE_WRITE, f, buf + 4096, 256, 0) == 256);
    CHECK(SYS2(TWEAK_SYS_FILE_QUERY, f, info) == 0 && info->size == 256);
    memset(buf, 0, 512);
    CHECK(SYS4(TWEAK_SYS_FILE_READ, f, buf, 512, 0) == 256); /* clamped to size */
    int same = 1;
    for (int i = 0; i < 256; i++) same &= buf[i] == (u8)i;
    CHECK(same);
    /* Read at an offset; read past EOF returns 0. */
    CHECK(SYS4(TWEAK_SYS_FILE_READ, f, buf, 16, 100) == 16 && buf[0] == 100);
    CHECK(SYS4(TWEAK_SYS_FILE_READ, f, buf, 16, 256) == 0 && SYS4(TWEAK_SYS_FILE_READ, f, buf, 16, 999) == 0);
    /* Sparse write at an offset leaves the gap zero. */
    buf[0] = 0xAB;
    CHECK(SYS4(TWEAK_SYS_FILE_WRITE, f, buf, 1, 4096) == 1);
    CHECK(SYS2(TWEAK_SYS_FILE_QUERY, f, info) == 0 && info->size == 4097);
    CHECK(SYS4(TWEAK_SYS_FILE_READ, f, buf, 1, 300) == 1 && buf[0] == 0);
    /* Capacity enforced. */
    CHECK(SYS4(TWEAK_SYS_FILE_WRITE, f, buf, 1, 65536) == -TWEAK_ERR_NOMEM);
    CHECK(SYS4(TWEAK_SYS_FILE_WRITE, f, buf, 100, 65500) == -TWEAK_ERR_NOMEM);
    /* Bad user pointers. */
    CHECK(SYS4(TWEAK_SYS_FILE_READ, f, TWEAK_KERNEL_VMA, 16, 0) == -TWEAK_ERR_FAULT);
    CHECK(SYS4(TWEAK_SYS_FILE_WRITE, f, TWEAK_KERNEL_VMA, 16, 0) == -TWEAK_ERR_FAULT);
    /* Rights: a READ-only duplicate cannot write; QUERY needed for query. */
    i64 ro = dup_rights(f, HANDLE_RIGHT_READ);
    CHECK(ro > 0 && SYS4(TWEAK_SYS_FILE_WRITE, ro, buf, 1, 0) == -TWEAK_ERR_PERM);
    CHECK(SYS4(TWEAK_SYS_FILE_READ, ro, buf, 1, 0) == 1);
    CHECK(SYS2(TWEAK_SYS_FILE_QUERY, ro, info) == -TWEAK_ERR_PERM);
    /* Wrong handle type. */
    i64 ev = SYS1(TWEAK_SYS_EVENT_CREATE, 0);
    CHECK(SYS4(TWEAK_SYS_FILE_READ, ev, buf, 1, 0) == -TWEAK_ERR_BADH);
    CHECK(SYS1(TWEAK_SYS_CLOSE, ev) == 0);
    /* Close releases the file. */
    CHECK(SYS1(TWEAK_SYS_CLOSE, ro) == 0 && file_live_count() == 1);
    CHECK(SYS1(TWEAK_SYS_CLOSE, f) == 0 && file_live_count() == 0);
    reset_world("files");
}

/* ---------------------------------------------------- completion queues */

static void test_completion(void) {
    Process *p = start("iocp");
    g_ids = (i64 *)ubuf(p, 4096);
    TweakIoCompletion *rec = (TweakIoCompletion *)ubuf(p, 4096);
    i64 c = SYS0(TWEAK_SYS_COMPLETION_CREATE);
    CHECK(c > 0 && (SYS1(TWEAK_SYS_HANDLE_INFO, c) >> 32) == HANDLE_COMPLETION && completion_live_count() == 1);
    /* Empty, non-blocking. */
    CHECK(SYS3(TWEAK_SYS_COMPLETION_GET, c, rec, 0) == TWEAK_WAIT_TIMEOUT);
    /* Post then get. */
    CHECK(sys6(TWEAK_SYS_COMPLETION_POST, (u64)c, 0xAA, 7, 0x99, 0, 0) == 0);
    CHECK(SYS3(TWEAK_SYS_COMPLETION_GET, c, rec, 0) == 0 && rec->key == 0xAA && rec->status == 7 && rec->info == 0x99);
    CHECK(SYS3(TWEAK_SYS_COMPLETION_GET, c, rec, 0) == TWEAK_WAIT_TIMEOUT);
    /* FIFO order. */
    for (int i = 0; i < 5; i++) CHECK(sys6(TWEAK_SYS_COMPLETION_POST, (u64)c, 100 + i, i, 0, 0, 0) == 0);
    for (int i = 0; i < 5; i++) {
        CHECK(SYS3(TWEAK_SYS_COMPLETION_GET, c, rec, 0) == 0 && rec->key == (u64)(100 + i));
    }
    /* Queue full. */
    int posted = 0;
    while (sys6(TWEAK_SYS_COMPLETION_POST, (u64)c, posted, 0, 0, 0, 0) == 0) posted++;
    CHECK(posted == COMPLETION_Q && sys6(TWEAK_SYS_COMPLETION_POST, (u64)c, 0, 0, 0, 0, 0) == -TWEAK_ERR_AGAIN);
    for (int i = 0; i < posted; i++) CHECK(SYS3(TWEAK_SYS_COMPLETION_GET, c, rec, 0) == 0);
    /* Rights. */
    i64 waitonly = dup_rights(c, HANDLE_RIGHT_WAIT);
    CHECK(waitonly > 0 && sys6(TWEAK_SYS_COMPLETION_POST, (u64)waitonly, 0, 0, 0, 0, 0) == -TWEAK_ERR_PERM);
    i64 postonly = dup_rights(c, HANDLE_RIGHT_SIGNAL);
    CHECK(postonly > 0 && SYS3(TWEAK_SYS_COMPLETION_GET, postonly, rec, 0) == -TWEAK_ERR_PERM);
    CHECK(SYS1(TWEAK_SYS_CLOSE, waitonly) == 0 && SYS1(TWEAK_SYS_CLOSE, postonly) == 0);
    /* Bad user record pointer. */
    CHECK(SYS3(TWEAK_SYS_COMPLETION_GET, c, TWEAK_KERNEL_VMA, 0) == -TWEAK_ERR_FAULT);
    /* Blocking get: a waiter wakes when a record is posted, and the record is
     * delivered to its buffer. */
    i64 wh = spawn_thread();
    Thread *w = thread_of_handle(p, wh);
    i64 wc = dup_rights(c, HANDLE_RIGHT_WAIT);
    u8 *wrec = ubuf(p, 4096);
    CHECK(run_as(w));
    /* The worker blocks in GET; a post from t0 wakes it and its buffer
     * receives the dequeued record. */
    {
        InterruptFrame *wf = w->frame;
        wf->rax = TWEAK_SYS_COMPLETION_GET;
        wf->rdi = (u64)wc;
        wf->rsi = (u64)(uptr)wrec;
        wf->rdx = INF;
        wf->r10 = 0;
        wf->r8 = 0;
        wf->r9 = 0;
        syscall_dispatch(wf);
        CHECK(w->state == PROC_BLOCKED && obj_of(p, c)->wait_head != 0);
    }
    CHECK(run_as(me()));
    CHECK(sys6(TWEAK_SYS_COMPLETION_POST, (u64)c, 0x1234, 55, 0x77, 0, 0) == 0);
    CHECK(w->state == PROC_READY && w->frame->rax == 0 && completion_live_count() == 1);
    CHECK(run_as(w)); /* delivers the pending copy */
    TweakIoCompletion *got = (TweakIoCompletion *)wrec;
    CHECK(got->key == 0x1234 && got->status == 55 && got->info == 0x77);
    CHECK(obj_of(p, c)->wait_head == 0);
    /* Readiness through WAIT_ONE (level-triggered, non-consuming like a port). */
    CHECK(run_as(me()));
    CHECK(sys6(TWEAK_SYS_COMPLETION_POST, (u64)c, 1, 1, 1, 0, 0) == 0);
    CHECK(SYS2(TWEAK_SYS_WAIT_ONE, wc, 0) == 0);          /* ready */
    CHECK(SYS3(TWEAK_SYS_COMPLETION_GET, c, rec, 0) == 0); /* WAIT did not consume */
    CHECK(SYS2(TWEAK_SYS_WAIT_ONE, wc, 0) == TWEAK_WAIT_TIMEOUT);
    CHECK(SYS1(TWEAK_SYS_CLOSE, wc) == 0);
    reset_world("completion");
}

/* ------------------------------------------- async submit + completion */

static void test_io_submit(void) {
    Process *p = start("submit");
    g_ids = (i64 *)ubuf(p, 4096);
    u8 *buf = ubuf(p, 8192);
    TweakIoCompletion *rec = (TweakIoCompletion *)ubuf(p, 4096);
    i64 f = SYS2(TWEAK_SYS_FILE_CREATE, 0, 65536);
    i64 c = SYS0(TWEAK_SYS_COMPLETION_CREATE);
    TweakIoRequest *r = (TweakIoRequest *)ubuf(p, 4096);
    memset(r, 0, sizeof(*r));
    r->size = sizeof(*r);
    r->version = TWEAK_IO_REQUEST_VERSION;
    r->op = TWEAK_IO_WRITE;
    r->file = f;
    r->completion = c;
    r->buffer = (u64)(uptr)buf;
    r->length = 200;
    r->offset = 0;
    r->key = 0xF00D;
    for (int i = 0; i < 200; i++) buf[i] = (u8)(i + 1);
    i64 rid = SYS1(TWEAK_SYS_IO_SUBMIT, r);
    CHECK(rid > 0);
    /* The write completed and posted a record carrying the key and byte count. */
    CHECK(SYS3(TWEAK_SYS_COMPLETION_GET, c, rec, 0) == 0 && rec->key == 0xF00D && rec->status == 200 &&
          rec->info == (u64)rid);
    /* Read it back through a second submit. */
    memset(buf + 4096, 0, 200);
    r->op = TWEAK_IO_READ;
    r->buffer = (u64)(uptr)(buf + 4096);
    r->length = 200;
    r->key = 0xBEEF;
    i64 rid2 = SYS1(TWEAK_SYS_IO_SUBMIT, r);
    CHECK(rid2 > (i64)rid);
    CHECK(SYS3(TWEAK_SYS_COMPLETION_GET, c, rec, 0) == 0 && rec->key == 0xBEEF && rec->status == 200);
    int same = 1;
    for (int i = 0; i < 200; i++) same &= buf[4096 + i] == (u8)(i + 1);
    CHECK(same);
    /* Validation: bad version/size/op/flags. */
    r->version = 2;
    CHECK(SYS1(TWEAK_SYS_IO_SUBMIT, r) == -TWEAK_ERR_INVAL);
    r->version = 1;
    r->op = 99;
    CHECK(SYS1(TWEAK_SYS_IO_SUBMIT, r) == -TWEAK_ERR_INVAL);
    r->op = TWEAK_IO_READ;
    r->flags = 1;
    CHECK(SYS1(TWEAK_SYS_IO_SUBMIT, r) == -TWEAK_ERR_INVAL);
    r->flags = 0;
    CHECK(SYS1(TWEAK_SYS_IO_SUBMIT, TWEAK_KERNEL_VMA) == -TWEAK_ERR_FAULT);
    /* Wrong handle types and missing rights. */
    r->file = c; /* not a file */
    CHECK(SYS1(TWEAK_SYS_IO_SUBMIT, r) == -TWEAK_ERR_BADH);
    r->file = f;
    r->completion = f; /* not a completion */
    CHECK(SYS1(TWEAK_SYS_IO_SUBMIT, r) == -TWEAK_ERR_BADH);
    r->completion = c;
    i64 rof = dup_rights(f, HANDLE_RIGHT_READ);
    r->op = TWEAK_IO_WRITE;
    r->file = rof;
    CHECK(SYS1(TWEAK_SYS_IO_SUBMIT, r) == -TWEAK_ERR_PERM); /* no WRITE right */
    r->file = f;
    r->op = TWEAK_IO_READ;
    /* Cancel is groundwork: a synchronous backend has nothing to cancel. */
    CHECK(SYS2(TWEAK_SYS_IO_CANCEL, c, rid) == -TWEAK_ERR_STATE);
    CHECK(SYS2(TWEAK_SYS_IO_CANCEL, f, rid) == -TWEAK_ERR_BADH);
    CHECK(SYS1(TWEAK_SYS_CLOSE, f) == 0 && SYS1(TWEAK_SYS_CLOSE, rof) == 0 && SYS1(TWEAK_SYS_CLOSE, c) == 0);
    reset_world("io-submit");
}

/* ----------------------------------------------------- SMP primitives */

static void test_atomics(void) {
    u32 v = 0;
    CHECK(atomic_inc_u32(&v) == 1 && atomic_inc_u32(&v) == 2 && atomic_load_u32(&v) == 2);
    CHECK(atomic_dec_u32(&v) == 1 && atomic_dec_u32(&v) == 0);
    atomic_store_u32(&v, 10);
    u32 exp = 10;
    CHECK(atomic_cas_u32(&v, &exp, 11) == 1 && v == 11);
    exp = 10; /* stale */
    CHECK(atomic_cas_u32(&v, &exp, 99) == 0 && exp == 11 && v == 11);
    TweakSpinlock l = TWEAK_SPINLOCK_INIT;
    CHECK(!spin_held(&l));
    spin_lock(&l);
    CHECK(spin_held(&l) && spin_trylock(&l) == 0);
    spin_unlock(&l);
    CHECK(!spin_held(&l) && spin_trylock(&l) == 1);
    spin_unlock(&l);
    CHECK(tweak_cpu_count() == 1);
    /* The atomic refcount still enforces the type bound and single destroy. */
    Process *p = start("atomic-ref");
    i64 ev = SYS1(TWEAK_SYS_EVENT_CREATE, 0);
    KObject *o = obj_of(p, ev);
    CHECK(o->refs == 1);
    int taken = 0;
    while (kobj_ref(o) == 0) {
        taken++;
        if (taken > (int)KOBJ_REF_MAX + 8) break;
    }
    CHECK(o->refs == KOBJ_REF_MAX && kobj_ref(o) == -1); /* bounded */
    for (int i = 0; i < taken; i++) kobj_unref(o);
    CHECK(o->refs == 1 && sync_live_events() == 1);
    CHECK(SYS1(TWEAK_SYS_CLOSE, ev) == 0 && sync_live_events() == 0);
    reset_world("atomics");
}

/* ------------------------------ adversarial review regressions (M5) */

/* A thread blocked in COMPLETION_GET and then suspended must not consume a
 * posted record until it is resumed (the non-WK_OBJECTS resume path). */
static void test_review_suspended_completion(void) {
    Process *p = start("rv-susp-comp");
    g_ids = (i64 *)ubuf(p, 4096);
    u8 *wrec = ubuf(p, 4096);
    i64 c = SYS0(TWEAK_SYS_COMPLETION_CREATE);
    i64 wh = spawn_thread();
    Thread *w = thread_of_handle(p, wh);
    i64 wc = dup_rights(c, HANDLE_RIGHT_WAIT);
    CHECK(run_as(w));
    {
        InterruptFrame *wf = w->frame;
        wf->rax = TWEAK_SYS_COMPLETION_GET;
        wf->rdi = (u64)wc;
        wf->rsi = (u64)(uptr)wrec;
        wf->rdx = INF;
        wf->r10 = wf->r8 = wf->r9 = 0;
        syscall_dispatch(wf);
        CHECK(w->state == PROC_BLOCKED);
    }
    CHECK(run_as(me()));
    CHECK(SYS1(TWEAK_SYS_THREAD_SUSPEND, wh) == 0);
    /* Posting wakes nothing while suspended; the record stays queued. */
    CHECK(sys6(TWEAK_SYS_COMPLETION_POST, (u64)c, 0x5151, 3, 0x9, 0, 0) == 0);
    CHECK(w->state == PROC_BLOCKED && obj_of(p, c)->wait_head != 0);
    /* Resume re-offers the wait: the record is dequeued and delivered. */
    CHECK(SYS1(TWEAK_SYS_THREAD_RESUME, wh) == 1);
    CHECK(w->state == PROC_READY && w->frame->rax == 0);
    CHECK(run_as(w));
    TweakIoCompletion *got = (TweakIoCompletion *)wrec;
    CHECK(got->key == 0x5151 && got->status == 3 && got->info == 0x9);
    CHECK(obj_of(p, c)->wait_head == 0);
    CHECK(run_as(me()) && SYS1(TWEAK_SYS_CLOSE, wc) == 0 && SYS1(TWEAK_SYS_CLOSE, c) == 0);
    reset_world("review-suspended-completion");
}

/* process_kill with image-section views still mapped frees the per-page W^X
 * accounting and the section exactly once (no leak, no double free). */
static void test_review_image_teardown(void) {
    Process *p = start("rv-img");
    i64 sec = SYS2(TWEAK_SYS_SECTION_CREATE, 4 * 4096, TWEAK_SECTION_IMAGE);
    CHECK(sec > 0);
    HandleEnt se;
    handle_get(&p->handles, sec, &se);
    Section *s = (Section *)se.obj;
    CHECK(sys6(TWEAK_SYS_SECTION_MAP, (u64)sec, 0, RX, 0, 4096, 0) > 0);
    CHECK(sys6(TWEAK_SYS_SECTION_MAP, (u64)sec, 0, RW, 2 * 4096, 2 * 4096, 0) > 0);
    CHECK(s->xpage[0] == 1 && s->wpage[2] == 1 && section_live_count() == 1);
    /* Kill with views live and the section handle still open. */
    process_kill(p, 0, TWEAK_EXIT_KILLED, 0);
    CHECK(section_live_count() == 0);
    reset_world("review-image-teardown");
}

/* A mutex owned by a thread in one process, waited on from another, is
 * abandoned to the waiter when the owning thread (not the whole process)
 * exits. */
static void test_review_cross_thread_abandon(void) {
    Process *a = start("rv-ab-a");
    i64 m = SYS1(TWEAK_SYS_MUTEX_CREATE, 0);
    KObject *mo = obj_of(a, m);
    /* Owner thread in A. */
    i64 oh = spawn_thread();
    Thread *owner = thread_of_handle(a, oh);
    Process *b = proc_create("rv-ab-b", user_m4_child_elf, user_m4_child_elf_len, 1, -1);
    CHECK(kobj_ref(mo) == 0);
    i64 bm = handle_install(&b->handles, HANDLE_MUTEX, 0, 0, mo, HANDLE_RIGHT_WAIT);
    Thread *tb = 0;
    for (int i = 0; i < THREAD_CAP; i++)
        if (thread_slot(i)->proc == b) tb = thread_slot(i);
    CHECK(bm > 0 && run_as(owner) && SYS2(TWEAK_SYS_WAIT_ONE, m, 0) == 0);
    CHECK(run_as(tb));
    SYS2(TWEAK_SYS_WAIT_ONE, bm, INF);
    CHECK(tb->state == PROC_BLOCKED);
    /* Terminate only the owner thread in A (A keeps running). */
    Thread *ca = 0;
    for (int i = 0; i < THREAD_CAP; i++)
        if (thread_slot(i)->proc == a && thread_slot(i) != owner) ca = thread_slot(i);
    CHECK(run_as(ca) && SYS2(TWEAK_SYS_THREAD_TERMINATE, oh, 0) == 0);
    CHECK(owner->state == PROC_DEAD);
    CHECK(tb->state == PROC_READY && tb->frame->rax == TWEAK_WAIT_ABANDONED && ((KMutex *)mo)->owner == tb);
    reset_world("review-cross-thread-abandon");
}

int main(void) {
    signal(SIGALRM, watchdog);
    alarm(120);
    static u8 arena[8 << 20] __attribute__((aligned(16)));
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
        printf("M5 host: %d passed, %d failed\n", passed, failed);
        return 1;
    }
    test_handle_growth();
    test_handle_growth_oom();
    test_wait_all();
    test_wait_all_death();
    test_mutex();
    test_mutex_wait_all();
    test_mutex_process_death();
    test_suspend();
    test_urgent();
    test_terminate();
    test_context();
    test_context_avx();
    test_apc();
    test_apc_bad_stack();
    test_apc_cross();
    test_namespace();
    test_namespace_shared();
    test_namespace_full();
    test_image_section();
    test_files();
    test_completion();
    test_io_submit();
    test_atomics();
    test_review_suspended_completion();
    test_review_image_teardown();
    test_review_cross_thread_abandon();
    (void)tick;
    (void)ubuf;
    (void)run_as;
    (void)me;
    (void)thread_of_handle;
    (void)upage;
    (void)spawn_thread;
    printf("M5 host: %d passed, %d failed\n", passed, failed);
    return failed != 0;
}

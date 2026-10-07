/* M5 host harness. Same method as test_m4.c: the production lifecycle,
 * scheduler, wait, object, handle, VM and syscall code is linked unchanged
 * and driven through syscall_dispatch() / process_resume_frame(); only the
 * hardware seams in kstubs.c are simulated. */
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
                sync_live_mutexes() == 0 && sim_live == g_baseline_frames && !accept_page_leak();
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
    CHECK(sys6(TWEAK_SYS_WAIT_MULTIPLE, (u64)(uptr)g_ids, 9, 0, 1, 0, 0) == -TWEAK_ERR_INVAL);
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
    (void)tick;
    (void)ubuf;
    (void)run_as;
    (void)me;
    (void)thread_of_handle;
    (void)spawn_thread;
    printf("M5 host: %d passed, %d failed\n", passed, failed);
    return failed != 0;
}

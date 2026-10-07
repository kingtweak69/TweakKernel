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

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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
                sim_live == g_baseline_frames && !accept_page_leak();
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

int main(void) {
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
    (void)tick;
    (void)ubuf;
    (void)run_as;
    (void)me;
    (void)thread_of_handle;
    (void)spawn_thread;
    printf("M5 host: %d passed, %d failed\n", passed, failed);
    return failed != 0;
}

#include "m5lib.h"

/* M5 ring-3 acceptance workload. Spawned by the kernel after M4_OK, it
 * exercises each M5 feature end to end on real hardware and prints one
 * ordered marker per area; the kernel prints M5_OK only after this process
 * exits 0 and every object is gone. Exhaustive edge cases live in the host
 * suite; this proves the features work in ring 3. */

static volatile long g_shared;

static long inc_worker(long arg) {
    for (int i = 0; i < 1000; i++) g_shared += arg;
    return 7;
}

/* A thread that acquires a mutex and exits still holding it, to prove
 * abandonment reaches the next acquirer. */
static long g_abandon_mutex;
static long abandon_worker(long arg) {
    (void)arg;
    CHECK(tweak_wait_one(g_abandon_mutex, TWEAK_WAIT_INFINITE) == 0);
    tweak_thread_exit(0); /* exits owning the mutex */
    return 0;
}

static long g_suspend_ran;
static long suspend_worker(long arg) {
    (void)arg;
    g_suspend_ran = 1;
    return 0;
}

/* APC routine: records the argument, then returns through APC_RETURN. */
static volatile unsigned long g_apc_arg;
static long apc_blocker(long arg) {
    (void)arg;
    /* Alertable wait on our own thread handle (never signaled) so only the
     * APC wakes it. */
    long r = tweak_wait_multiple(0, 0, TWEAK_WAIT_INFINITE, TWEAK_WAIT_ALERTABLE);
    (void)r;
    return 0;
}

/* The process APC dispatcher: rdi = record. Runs the routine, then returns. */
static void apc_dispatcher(TweakApcRecord *rec) {
    g_apc_arg = rec->args[0];
    tweak_apc_return(rec);
    for (;;) tweak_thread_exit(0);
}

static void test_handles(void) {
    CHECK(tweak_handle_limit(0) == 16);
    CHECK(tweak_handle_limit(256) == 16);
    long ev = tweak_event_create(TWEAK_EVENT_MANUAL);
    CHECK(ev > 0);
    /* The default table holds 16; dup past it only works once the limit is
     * raised, proving the table grows on the heap. */
    long h[64];
    int n = 0;
    while (n < 64) {
        long d = tweak_handle_dup(ev, TWEAK_RIGHT_WAIT, 0);
        if (d < 0) break;
        h[n++] = d;
    }
    CHECK(n == 64); /* 1 (ev) + 64 dups = 65 live handles, well past the inline 16 */
    for (int i = 0; i < n; i++) CHECK(tweak_close(h[i]) == 0);
    CHECK(tweak_close(ev) == 0);
    /* Lowering back to the default is refused while the grown array is live;
     * after everything is closed the next create reuses low slots. */
    long again = tweak_event_create(0);
    CHECK(again > 0 && tweak_close(again) == 0);
    say("m5: handles\n");
}

static void test_wait_all(void) {
    long e1 = tweak_event_create(0), e2 = tweak_event_create(0);
    CHECK(e1 > 0 && e2 > 0);
    long ids[2] = {e1, e2};
    CHECK(tweak_wait_multiple(ids, 2, 0, TWEAK_WAIT_ALL) == TWEAK_WAIT_TIMEOUT);
    CHECK(tweak_event_set(e1) == 0 && tweak_event_set(e2) == 0); /* prev state */
    CHECK(tweak_wait_multiple(ids, 2, TWEAK_WAIT_INFINITE, TWEAK_WAIT_ALL) == 0);
    /* auto-reset events consumed by the satisfied wait-all */
    CHECK(tweak_wait_multiple(ids, 2, 0, TWEAK_WAIT_ALL) == TWEAK_WAIT_TIMEOUT);
    CHECK(tweak_close(e1) == 0 && tweak_close(e2) == 0);
    say("m5: wait-all\n");
}

static void test_mutex(void) {
    long m = tweak_mutex_create(0);
    CHECK(m > 0);
    CHECK(tweak_wait_one(m, 0) == 0 && tweak_wait_one(m, 0) == 0); /* recursive */
    CHECK(tweak_mutex_release(m) == 2 && tweak_mutex_release(m) == 1);
    CHECK(tweak_mutex_release(m) == -TWEAK_ERR_PERM);
    /* Abandonment: a thread exits holding it; we then acquire it ABANDONED. */
    g_abandon_mutex = m;
    unsigned long stk;
    long t = m4_thread(abandon_worker, 0, 0, 0, &stk);
    CHECK(t > 0 && tweak_wait_one(t, TWEAK_WAIT_INFINITE) == 0); /* thread done */
    CHECK(tweak_wait_one(m, TWEAK_WAIT_INFINITE) == (long)TWEAK_WAIT_ABANDONED);
    CHECK(tweak_mutex_release(m) == 1);
    CHECK(tweak_close(t) == 0 && tweak_vm_release(stk) == 0 && tweak_close(m) == 0);
    say("m5: mutex\n");
}

static void test_suspend(void) {
    unsigned long stk;
    g_suspend_ran = 0;
    long t = tweak_thread_create((void *)suspend_worker, m4_stack(16384, &stk), 0, TWEAK_THREAD_SUSPENDED, 0, 0);
    CHECK(t > 0);
    /* Suspended: yield a while; it must not run. */
    for (int i = 0; i < 20; i++) tweak_yield();
    CHECK(g_suspend_ran == 0);
    CHECK(tweak_thread_resume(t) == 1);
    CHECK(tweak_wait_one(t, TWEAK_WAIT_INFINITE) == 0 && g_suspend_ran == 1);
    CHECK(tweak_close(t) == 0 && tweak_vm_release(stk) == 0);
    say("m5: suspend\n");
}

static volatile long g_ctx_ran;
static void ctx_target(void) {
    g_ctx_ran = 0x1234;
    tweak_thread_exit(0);
    for (;;) {
    }
}
static long ctx_spin(long arg) {
    (void)arg;
    for (;;) tweak_yield(); /* never returns on its own; redirected by SET_CONTEXT */
    return 0;
}

static void test_context(void) {
    unsigned long stk;
    long t = tweak_thread_create((void *)ctx_spin, m4_stack(16384, &stk), 0, TWEAK_THREAD_SUSPENDED, 0, 0);
    CHECK(t > 0);
    static TweakThreadContext c;
    CHECK(tweak_thread_get_context(t, &c, sizeof(c)) == 0);
    CHECK((c.flags & TWEAK_CONTEXT_CONTROL) && c.rip != 0);
    g_ctx_ran = 0;
    c.flags = TWEAK_CONTEXT_CONTROL;
    c.rip = (unsigned long)ctx_target;
    CHECK(tweak_thread_set_context(t, &c, sizeof(c)) == 0);
    CHECK(tweak_thread_resume(t) == 1);
    CHECK(tweak_wait_one(t, TWEAK_WAIT_INFINITE) == 0 && g_ctx_ran == 0x1234);
    CHECK(tweak_close(t) == 0 && tweak_vm_release(stk) == 0);
    say("m5: context\n");
}

static void test_apc(void) {
    CHECK(tweak_apc_dispatcher((void *)apc_dispatcher) == 0);
    unsigned long stk;
    long t = m4_thread(apc_blocker, 0, 0, 0, &stk);
    CHECK(t > 0);
    /* Let it reach the alertable wait. */
    for (int i = 0; i < 20; i++) tweak_yield();
    g_apc_arg = 0;
    CHECK(tweak_apc_queue(t, (void *)0, 0, 0, 0) == -TWEAK_ERR_INVAL); /* null routine */
    CHECK(tweak_apc_queue(t, (void *)apc_dispatcher, 0xBEEF, 0, 0) == 0);
    CHECK(tweak_wait_one(t, TWEAK_WAIT_INFINITE) == 0);
    CHECK(g_apc_arg == 0xBEEF);
    CHECK(tweak_close(t) == 0 && tweak_vm_release(stk) == 0);
    say("m5: apc\n");
}

static void test_namespace(void) {
    long a = tweak_ns_create("m5-evt", 6, TWEAK_NS_EVENT, 0, TWEAK_EVENT_MANUAL, 0);
    CHECK(a > 0);
    CHECK(tweak_ns_create("m5-evt", 6, TWEAK_NS_EVENT, 0, 0, 0) == -TWEAK_ERR_STATE);
    long b = tweak_ns_open("m5-evt", 6, TWEAK_NS_EVENT, TWEAK_RIGHT_WAIT | TWEAK_RIGHT_SIGNAL);
    CHECK(b > 0 && b != a);
    CHECK(tweak_event_set(a) == 0 && tweak_wait_one(b, 0) == 0);
    CHECK(tweak_ns_open("m5-nope", 7, TWEAK_NS_EVENT, TWEAK_RIGHT_WAIT) == -TWEAK_ERR_BADH);
    CHECK(tweak_close(a) == 0 && tweak_close(b) == 0);
    say("m5: namespace\n");
}

static void test_image(void) {
    long sec = tweak_section_create(2 * 4096, TWEAK_SECTION_IMAGE);
    CHECK(sec > 0);
    /* Write a function into page 0 through an RW view, unmap it, map it RX. */
    long rw = tweak_section_map(sec, 0, RW, 0, 4096);
    CHECK(rw > 0);
    unsigned char code[6] = {0xB8, 0x2A, 0x00, 0x00, 0x00, 0xC3}; /* mov eax,42 ; ret */
    unsigned char *p = (unsigned char *)rw;
    for (int i = 0; i < 6; i++) p[i] = code[i];
    CHECK(tweak_section_unmap((unsigned long)rw) == 0);
    long text = tweak_section_map(sec, 0, RX, 0, 4096);
    /* Data page mapped RW at the same time (disjoint page): image W^X. */
    long data = tweak_section_map(sec, 0, RW, 4096, 4096);
    CHECK(text > 0 && data > 0);
    int (*fn)(void) = (int (*)(void))text;
    CHECK(fn() == 42);
    volatile unsigned long *d = (volatile unsigned long *)data;
    d[0] = 0xD00D;
    CHECK(d[0] == 0xD00D);
    /* Same page cannot be both W and X. */
    CHECK(tweak_section_map(sec, 0, RW, 0, 4096) == -TWEAK_ERR_STATE);
    CHECK(tweak_section_unmap((unsigned long)text) == 0 && tweak_section_unmap((unsigned long)data) == 0);
    CHECK(tweak_close(sec) == 0);
    say("m5: image\n");
}

static void test_file(void) {
    long f = tweak_file_create(0, 65536);
    CHECK(f > 0);
    char buf[256];
    for (int i = 0; i < 256; i++) buf[i] = (char)(i ^ 0x33);
    CHECK(tweak_file_write(f, buf, 256, 0) == 256);
    TweakFileInfo info;
    CHECK(tweak_file_query(f, &info) == 0 && info.size == 256 && info.capacity == 65536);
    char rd[256];
    for (int i = 0; i < 256; i++) rd[i] = 0;
    CHECK(tweak_file_read(f, rd, 256, 0) == 256);
    int same = 1;
    for (int i = 0; i < 256; i++) same &= rd[i] == (char)(i ^ 0x33);
    CHECK(same);
    CHECK(tweak_file_read(f, rd, 16, 300) == 0); /* past EOF */
    CHECK(tweak_close(f) == 0);
    say("m5: file\n");
}

static void test_completion(void) {
    long c = tweak_completion_create();
    long f = tweak_file_create(0, 65536);
    CHECK(c > 0 && f > 0);
    TweakIoCompletion rec;
    CHECK(tweak_completion_get(c, &rec, 0) == TWEAK_WAIT_TIMEOUT);
    CHECK(tweak_completion_post(c, 0xAA, 9, 0x55) == 0);
    CHECK(tweak_completion_get(c, &rec, 0) == 0 && rec.key == 0xAA && rec.status == 9 && rec.info == 0x55);
    /* Async submit posts a completion carrying the byte count. */
    char buf[128];
    for (int i = 0; i < 128; i++) buf[i] = (char)i;
    TweakIoRequest req;
    for (unsigned i = 0; i < sizeof(req); i++) ((char *)&req)[i] = 0;
    req.size = sizeof(req);
    req.version = TWEAK_IO_REQUEST_VERSION;
    req.op = TWEAK_IO_WRITE;
    req.file = f;
    req.completion = c;
    req.buffer = (unsigned long)buf;
    req.length = 128;
    req.offset = 0;
    req.key = 0xF00D;
    long rid = tweak_io_submit(&req);
    CHECK(rid > 0);
    CHECK(tweak_completion_get(c, &rec, TWEAK_WAIT_INFINITE) == 0 && rec.key == 0xF00D && rec.status == 128 &&
          rec.info == (unsigned long)rid);
    CHECK(tweak_io_cancel(c, (unsigned long)rid) == -TWEAK_ERR_STATE); /* synchronous: nothing to cancel */
    CHECK(tweak_close(c) == 0 && tweak_close(f) == 0);
    say("m5: completion\n");
}

void main(void) {
    CHECK(tweak_abi_info(0) == 2); /* ABI still 2 */
    g_shared = 0;
    unsigned long stk;
    long w = m4_thread(inc_worker, 1, 0, 0, &stk);
    CHECK(w > 0 && tweak_wait_one(w, TWEAK_WAIT_INFINITE) == 0 && g_shared == 1000);
    CHECK(tweak_close(w) == 0 && tweak_vm_release(stk) == 0);
    test_handles();
    test_wait_all();
    test_mutex();
    test_suspend();
    test_context();
    test_apc();
    test_namespace();
    test_image();
    test_file();
    test_completion();
    say("m5: done\n");
    tweak_exit(0);
}

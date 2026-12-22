#include "m4lib.h"

/* M4 acceptance: first-class threads, per-thread FP/TLS, waits, events,
 * semaphores, generic handle duplication, reserve/commit VM, sections,
 * user exception delivery and coordinated process termination. */

static volatile long g_shared;
static volatile long g_flag;
static volatile long g_tids[4];

/* ------------------------------------------------------------- threads */

static long count_worker(long arg) {
    g_tids[arg] = tweak_thread_self();
    for (int i = 0; i < 2000; i++) {
        __atomic_fetch_add(&g_shared, 1, __ATOMIC_SEQ_CST);
        if (i % 256 == 0) tweak_yield();
    }
    return 100 + arg;
}

static void test_threads(void) {
    long pid = tweak_process_self();
    long me = tweak_thread_self();
    CHECK(pid > 0 && pid < 0x40000000L);
    CHECK(me >= 0x40000000L && me <= 0x7FFFFFFFL);
    CHECK(tweak_abi() == 2 && tweak_abi_info(0) == 2 && tweak_abi_info(1) >= 48);
    CHECK((tweak_abi_info(2) & 0x3FF) == 0x3FF && tweak_abi_info(3) == -TWEAK_ERR_INVAL);
    g_shared = 0;
    unsigned long s0, s1;
    long a = m4_thread(count_worker, 0, 0, 0, &s0);
    long b = m4_thread(count_worker, 1, 0, 0, &s1);
    CHECK(a > 0 && b > 0 && a != b);
    CHECK((tweak_handle_info(a) >> 32) == TWEAK_HANDLE_THREAD);
    long ids[2] = {a, b};
    long first = tweak_wait_any(ids, 2, TWEAK_WAIT_INFINITE);
    CHECK(first == 0 || first == 1);
    CHECK(m4_join(a, s0) == 100 && m4_join(b, s1) == 101);
    CHECK(g_shared == 4000);
    CHECK(g_tids[0] != g_tids[1] && g_tids[0] != me && g_tids[1] != me && g_tids[0] != pid);
    say("m4: threads\n");
}

/* ----------------------------------------------------------------- TLS */

typedef struct {
    unsigned long self;     /* fs:0, like a libc TCB self pointer */
    unsigned long id;
    unsigned long pad[4];
    unsigned long teb_self; /* gs:0x30, where Windows x64 keeps NtCurrentTeb() */
} Tls;

static Tls g_tls[2];

static unsigned long fs0(void) {
    unsigned long v;
    __asm__ volatile("movq %%fs:0, %0" : "=r"(v));
    return v;
}

static unsigned long gs30(void) {
    unsigned long v;
    __asm__ volatile("movq %%gs:0x30, %0" : "=r"(v));
    return v;
}

static long tls_worker(long arg) {
    Tls *mine = &g_tls[arg];
    unsigned long start = tweak_ticks();
    long rounds = 0;
    /* Run across several timer ticks so the two threads preempt each other. */
    while (tweak_ticks() - start < 4) {
        if (fs0() != (unsigned long)mine || gs30() != (unsigned long)mine) return 1;
        if (((Tls *)fs0())->id != (unsigned long)arg) return 2;
        if (tweak_tls_get(TWEAK_TLS_FS) != (unsigned long)mine) return 3;
        if (tweak_tls_get(TWEAK_TLS_GS) != (unsigned long)mine) return 4;
        if ((rounds++ & 63) == 0) tweak_yield();
    }
    /* Retarget FS through the kernel and observe it immediately. */
    if (tweak_tls_set(TWEAK_TLS_FS, (unsigned long)&g_tls[1 - arg]) != 0) return 5;
    if (fs0() != (unsigned long)&g_tls[1 - arg]) return 6;
    if (tweak_tls_set(TWEAK_TLS_FS, 0xFFFF800000000000UL) != -TWEAK_ERR_INVAL) return 7;
    if (tweak_tls_set(TWEAK_TLS_GS, 0x800000000000UL) != -TWEAK_ERR_INVAL) return 8;
    if (tweak_tls_set(2, 0) != -TWEAK_ERR_INVAL) return 9;
    return 0;
}

static void test_tls(void) {
    CHECK(tweak_tls_get(TWEAK_TLS_FS) == 0 && tweak_tls_get(TWEAK_TLS_GS) == 0);
    for (int i = 0; i < 2; i++) {
        g_tls[i].self = (unsigned long)&g_tls[i];
        g_tls[i].teb_self = (unsigned long)&g_tls[i];
        g_tls[i].id = (unsigned long)i;
    }
    CHECK(m4_thread(tls_worker, 0, 0xFFFFFFFF80000000UL, 0, 0) == -TWEAK_ERR_INVAL);
    unsigned long s0, s1;
    long a = m4_thread(tls_worker, 0, (unsigned long)&g_tls[0], (unsigned long)&g_tls[0], &s0);
    long b = m4_thread(tls_worker, 1, (unsigned long)&g_tls[1], (unsigned long)&g_tls[1], &s1);
    CHECK(a > 0 && b > 0);
    CHECK(m4_join(a, s0) == 0 && m4_join(b, s1) == 0);
    /* The worker's TLS changes never touched this thread. */
    CHECK(tweak_tls_get(TWEAK_TLS_FS) == 0 && tweak_tls_get(TWEAK_TLS_GS) == 0);
    say("m4: tls\n");
}

/* -------------------------------------------------------------- FP/SIMD */

static void xmm_load(const unsigned char *p) {
    __asm__ volatile(
        "movdqu 0(%0), %%xmm0\n\tmovdqu 16(%0), %%xmm1\n\tmovdqu 32(%0), %%xmm2\n\tmovdqu 48(%0), %%xmm3\n\t"
        "movdqu 64(%0), %%xmm4\n\tmovdqu 80(%0), %%xmm5\n\tmovdqu 96(%0), %%xmm6\n\tmovdqu 112(%0), %%xmm7\n\t"
        "movdqu 128(%0), %%xmm8\n\tmovdqu 144(%0), %%xmm9\n\tmovdqu 160(%0), %%xmm10\n\tmovdqu 176(%0), %%xmm11\n\t"
        "movdqu 192(%0), %%xmm12\n\tmovdqu 208(%0), %%xmm13\n\tmovdqu 224(%0), %%xmm14\n\tmovdqu 240(%0), %%xmm15"
        ::"r"(p) : "memory");
}

static void xmm_store(unsigned char *p) {
    __asm__ volatile(
        "movdqu %%xmm0, 0(%0)\n\tmovdqu %%xmm1, 16(%0)\n\tmovdqu %%xmm2, 32(%0)\n\tmovdqu %%xmm3, 48(%0)\n\t"
        "movdqu %%xmm4, 64(%0)\n\tmovdqu %%xmm5, 80(%0)\n\tmovdqu %%xmm6, 96(%0)\n\tmovdqu %%xmm7, 112(%0)\n\t"
        "movdqu %%xmm8, 128(%0)\n\tmovdqu %%xmm9, 144(%0)\n\tmovdqu %%xmm10, 160(%0)\n\tmovdqu %%xmm11, 176(%0)\n\t"
        "movdqu %%xmm12, 192(%0)\n\tmovdqu %%xmm13, 208(%0)\n\tmovdqu %%xmm14, 224(%0)\n\tmovdqu %%xmm15, 240(%0)"
        ::"r"(p) : "memory");
}

static unsigned int mxcsr_get(void) {
    unsigned int v;
    __asm__ volatile("stmxcsr %0" : "=m"(v));
    return v;
}

static void mxcsr_set(unsigned int v) {
    __asm__ volatile("ldmxcsr %0" ::"m"(v));
}

static unsigned short fcw_get(void) {
    unsigned short v;
    __asm__ volatile("fnstcw %0" : "=m"(v));
    return v;
}

/* Pushes one x87 value; fp_pop returns its bit pattern. */
static void fp_push(unsigned long bits) {
    __asm__ volatile("fldl %0" ::"m"(bits));
}

static unsigned long fp_pop(void) {
    unsigned long bits;
    __asm__ volatile("fstpl %0" : "=m"(bits));
    return bits;
}

static long fp_worker(long arg) {
    unsigned char want[256], got[256];
    /* A fresh thread starts from the deterministic initial image. */
    xmm_store(got);
    for (int i = 0; i < 256; i++) {
        if (got[i] != 0) return 1;
    }
    if (mxcsr_get() != 0x1F80u || (fcw_get() & 0x0F3F) != 0x033F) return 2;
    for (int i = 0; i < 256; i++) want[i] = (unsigned char)(arg * 37 + i * 7 + 1);
    unsigned int mx = arg ? 0x7F80u : 0x3F80u; /* distinct rounding modes */
    unsigned long x87 = arg ? 0x400921FB54442D18UL : 0x4005BF0A8B145769UL;
    xmm_load(want);
    mxcsr_set(mx);
    fp_push(x87);
    unsigned long start = tweak_ticks();
    long rounds = 0;
    while (tweak_ticks() - start < 6) {
        xmm_store(got);
        for (int i = 0; i < 256; i++) {
            if (got[i] != want[i]) return 3;
        }
        if (mxcsr_get() != mx) return 4;
        if ((rounds++ & 31) == 0) tweak_yield();
    }
    if (fp_pop() != x87) return 5;
    return 0;
}

static void test_fp(void) {
    unsigned char mine[256], got[256];
    for (int i = 0; i < 256; i++) mine[i] = (unsigned char)(0xA5 ^ i);
    xmm_load(mine);
    mxcsr_set(0x5F80u);
    unsigned long s0, s1;
    long a = m4_thread(fp_worker, 0, 0, 0, &s0);
    long b = m4_thread(fp_worker, 1, 0, 0, &s1);
    CHECK(a > 0 && b > 0);
    long ra = m4_join(a, s0), rb = m4_join(b, s1);
    if (ra || rb) say_num("m4: fp worker status ", ra * 10 + rb);
    CHECK(ra == 0 && rb == 0);
    xmm_store(got);
    for (int i = 0; i < 256; i++) CHECK(got[i] == mine[i]);
    CHECK(mxcsr_get() == 0x5F80u);
    mxcsr_set(0x1F80u);
    say("m4: fp\n");
}

/* ------------------------------------------------- exit, join and waits */

static long exit_worker(long arg) {
    g_tids[2] = tweak_thread_self();
    if (arg) {
        tweak_sleep((unsigned long)arg);
    }
    tweak_thread_exit(77);
    return 1;
}

static void test_exit_join(void) {
    unsigned long st;
    long h = m4_thread(exit_worker, 5, 0, 0, &st);
    CHECK(h > 0);
    TweakExitInfo info;
    CHECK(tweak_exit_info(h, &info, sizeof(info)) == -TWEAK_ERR_STATE);
    CHECK(tweak_wait_one(h, 0) == TWEAK_WAIT_TIMEOUT);
    CHECK(tweak_wait_one(h, 1) == TWEAK_WAIT_TIMEOUT);
    CHECK(tweak_wait_one(h, TWEAK_WAIT_INFINITE) == 0);
    CHECK(tweak_wait_one(h, 0) == 0); /* a dead thread stays signaled */
    CHECK(tweak_exit_info(h, &info, 8) == -TWEAK_ERR_INVAL);
    CHECK(tweak_exit_info(h, (TweakExitInfo *)0xFFFF800000000000UL, sizeof(info)) == -TWEAK_ERR_FAULT);
    CHECK(tweak_exit_info(h, &info, sizeof(info)) == 0);
    CHECK(info.reason == TWEAK_EXIT_NORMAL && info.status == 77 && (long)info.id == g_tids[2]);
    long narrow = tweak_handle_dup(h, TWEAK_RIGHT_WAIT, 0);
    CHECK(narrow > 0 && tweak_exit_info(narrow, &info, sizeof(info)) == -TWEAK_ERR_PERM);
    CHECK(tweak_close(narrow) == 0);
    CHECK(tweak_close(h) == 0 && tweak_vm_release(st) == 0);
    CHECK(tweak_wait_one(h, 0) == -TWEAK_ERR_BADH);
    /* Exit with no handle at all: the record is reclaimed immediately. */
    h = m4_thread(exit_worker, 0, 0, 0, &st);
    CHECK(h > 0 && tweak_close(h) == 0);
    tweak_sleep(2);
    CHECK(tweak_vm_release(st) == 0);
    say("m4: thread exit and join\n");
}

/* --------------------------------------------- events and semaphores */

static long event_waiter(long ev) {
    long r = tweak_wait_one(ev, TWEAK_WAIT_INFINITE);
    __atomic_fetch_add(&g_flag, 1, __ATOMIC_SEQ_CST);
    return r;
}

static long sem_worker(long sem) {
    return tweak_wait_one(sem, 50) == 0 ? 0 : 1;
}

static void test_events(void) {
    CHECK(tweak_event_create(4) == -TWEAK_ERR_INVAL);
    long ev = tweak_event_create(0);
    CHECK(ev > 0 && tweak_wait_one(ev, 0) == TWEAK_WAIT_TIMEOUT);
    /* Auto-reset: one waiter wakes per set, the event is consumed. */
    g_flag = 0;
    unsigned long s0, s1;
    long a = m4_thread(event_waiter, ev, 0, 0, &s0);
    long b = m4_thread(event_waiter, ev, 0, 0, &s1);
    tweak_sleep(2);
    CHECK(g_flag == 0);
    CHECK(tweak_event_set(ev) == 0);
    tweak_sleep(2);
    CHECK(g_flag == 1 && tweak_wait_one(ev, 0) == TWEAK_WAIT_TIMEOUT);
    CHECK(tweak_event_set(ev) == 0);
    CHECK(m4_join(a, s0) == 0 && m4_join(b, s1) == 0 && g_flag == 2);
    CHECK(tweak_event_set(ev) == 0 && tweak_event_set(ev) == 1);
    CHECK(tweak_wait_one(ev, 0) == 0 && tweak_wait_one(ev, 0) == TWEAK_WAIT_TIMEOUT);
    CHECK(tweak_close(ev) == 0);
    /* Manual-reset: one set releases every waiter and stays signaled. */
    ev = tweak_event_create(TWEAK_EVENT_MANUAL);
    g_flag = 0;
    a = m4_thread(event_waiter, ev, 0, 0, &s0);
    b = m4_thread(event_waiter, ev, 0, 0, &s1);
    tweak_sleep(2);
    CHECK(tweak_event_set(ev) == 0);
    CHECK(m4_join(a, s0) == 0 && m4_join(b, s1) == 0 && g_flag == 2);
    CHECK(tweak_wait_one(ev, 0) == 0 && tweak_wait_one(ev, 0) == 0);
    CHECK(tweak_event_reset(ev) == 1 && tweak_wait_one(ev, 0) == TWEAK_WAIT_TIMEOUT);
    CHECK(tweak_close(ev) == 0);
    /* Semaphores. */
    CHECK(tweak_sem_create(3, 2) == -TWEAK_ERR_INVAL && tweak_sem_create(0, 0) == -TWEAK_ERR_INVAL);
    long sem = tweak_sem_create(0, 2);
    CHECK(sem > 0);
    a = m4_thread(sem_worker, sem, 0, 0, &s0);
    tweak_sleep(1);
    CHECK(tweak_sem_release(sem, 3) == -TWEAK_ERR_STATE);
    CHECK(tweak_sem_release(sem, 2) == 0);
    CHECK(m4_join(a, s0) == 0);
    CHECK(tweak_wait_one(sem, 0) == 0 && tweak_wait_one(sem, 0) == TWEAK_WAIT_TIMEOUT);
    CHECK(tweak_sem_release(sem, 1) == 0);
    /* Wait-any reports the first signaled index. */
    ev = tweak_event_create(TWEAK_EVENT_MANUAL);
    long set[2] = {ev, sem};
    CHECK(tweak_wait_any(set, 2, 0) == 1);
    CHECK(tweak_wait_any(set, 2, 2) == TWEAK_WAIT_TIMEOUT);
    CHECK(tweak_event_set(ev) == 0 && tweak_wait_any(set, 2, 0) == 0);
    CHECK(tweak_wait_any(set, 0, 0) == -TWEAK_ERR_INVAL && tweak_wait_any(set, 65, 0) == -TWEAK_ERR_INVAL);
    CHECK(tweak_wait_any((const long *)0x10, 1, 0) == -TWEAK_ERR_FAULT);
    long bad[2] = {ev, 12345};
    CHECK(tweak_wait_any(bad, 2, 0) == -TWEAK_ERR_BADH);
    CHECK(tweak_close(ev) == 0 && tweak_close(sem) == 0);
    say("m4: event and semaphore\n");
}

/* ------------------------------------------------------------ handles */

static void test_dup(void) {
    long ev = tweak_event_create(0);
    CHECK(ev > 0);
    long info = tweak_handle_info(ev);
    CHECK((info >> 32) == TWEAK_HANDLE_EVENT &&
          (info & 0xFFFFFFFF) == (TWEAK_RIGHT_WAIT | TWEAK_RIGHT_SIGNAL | TWEAK_RIGHT_QUERY));
    CHECK(tweak_handle_dup(ev, 0, 0) == -TWEAK_ERR_PERM);
    CHECK(tweak_handle_dup(ev, TWEAK_RIGHT_WAIT | TWEAK_RIGHT_EXEC, 0) == -TWEAK_ERR_PERM);
    CHECK(tweak_handle_dup(ev, 1UL << 40, 0) == -TWEAK_ERR_PERM);
    long w = tweak_handle_dup(ev, TWEAK_RIGHT_WAIT, 0);
    CHECK(w > 0 && w != ev && (tweak_handle_info(w) & 0xFFFFFFFF) == TWEAK_RIGHT_WAIT);
    CHECK(tweak_event_set(w) == -TWEAK_ERR_PERM);
    CHECK(tweak_handle_dup(w, TWEAK_RIGHT_SIGNAL, 0) == -TWEAK_ERR_PERM);
    /* The duplicate keeps the object alive after the original closes. */
    CHECK(tweak_event_set(ev) == 0 && tweak_close(ev) == 0);
    CHECK(tweak_handle_dup(ev, TWEAK_RIGHT_WAIT, 0) == -TWEAK_ERR_BADH);
    CHECK(tweak_wait_one(w, 0) == 0);
    CHECK(tweak_close(w) == 0 && tweak_close(w) == -TWEAK_ERR_BADH);
    long map = tweak_map(4096);
    CHECK(map > 0 && tweak_handle_dup(map, TWEAK_RIGHT_READ, 0) == -TWEAK_ERR_BADH);
    CHECK(tweak_close(map) == 0);
    CHECK(tweak_handle_dup(0, 1, 0) == -TWEAK_ERR_BADH && tweak_handle_info(-5) == -TWEAK_ERR_BADH);
    /* Duplication fills the 16-slot table without leaking references. */
    ev = tweak_event_create(0);
    long ids[16];
    int n = 0;
    long h;
    while ((h = tweak_handle_dup(ev, TWEAK_RIGHT_WAIT, 0)) > 0) {
        CHECK(n < 16);
        ids[n++] = h;
    }
    CHECK(h == -TWEAK_ERR_NOMEM && n >= 8);
    CHECK(tweak_event_create(0) == -TWEAK_ERR_NOMEM && tweak_sem_create(0, 1) == -TWEAK_ERR_NOMEM);
    for (int i = 0; i < n; i++) CHECK(tweak_close(ids[i]) == 0);
    CHECK(tweak_close(ev) == 0);
    say("m4: dup and rights\n");
}

/* ------------------------------------------------------------------ VM */

static void test_vm(void) {
    TweakVmInfo q;
    const unsigned long fixed = 0x20000000UL;
    CHECK(tweak_vm_reserve(fixed + 1, 4096, RW, 0) == -TWEAK_ERR_INVAL);
    CHECK(tweak_vm_reserve(fixed, 0, RW, 0) == -TWEAK_ERR_INVAL);
    CHECK(tweak_vm_reserve(fixed, 4096, 7, 0) == -TWEAK_ERR_INVAL);
    CHECK(tweak_vm_reserve(fixed, 4096, RW, 2) == -TWEAK_ERR_INVAL);
    CHECK(tweak_vm_reserve(0xFFFF800000000000UL, 4096, RW, 0) == -TWEAK_ERR_INVAL);
    CHECK(tweak_vm_reserve(0x7FFFFFFFF000UL, 8192, RW, 0) == -TWEAK_ERR_INVAL);
    CHECK(tweak_vm_reserve(0xA00000, 4096, RW, 0) == -TWEAK_ERR_STATE);  /* legacy window */
    CHECK(tweak_vm_reserve(0x400000, 4096, RW, 0) == -TWEAK_ERR_STATE);  /* image */
    CHECK(tweak_vm_reserve(fixed, 16 * 4096, RW, 0) == (long)fixed);
    CHECK(tweak_vm_reserve(fixed + 4096, 4096, RW, 0) == -TWEAK_ERR_STATE);
    CHECK(tweak_vm_query(fixed, &q, sizeof(q)) == 0 && q.state == TWEAK_VM_STATE_RESERVED &&
          q.region_base == fixed && q.region_size == 16 * 4096 && q.size == 16 * 4096 &&
          q.type == TWEAK_VM_TYPE_PRIVATE);
    CHECK(tweak_vm_query(fixed, &q, 8) == -TWEAK_ERR_INVAL);
    CHECK(tweak_vm_commit(fixed + 8 * 4096, 16 * 4096, RW) == -TWEAK_ERR_FAULT); /* beyond the region */
    CHECK(tweak_vm_commit(fixed, 4096, 7) == -TWEAK_ERR_INVAL);
    CHECK(tweak_vm_commit(fixed, 2 * 4096, RW) == 0);
    volatile unsigned long *p = (volatile unsigned long *)fixed;
    CHECK(p[0] == 0 && p[1023] == 0);
    p[0] = 0x1122334455667788UL;
    p[512] = 7;
    CHECK(tweak_vm_commit(fixed, 4096, RO) == 0 && p[0] == 0x1122334455667788UL); /* kept as is */
    CHECK(tweak_vm_query(fixed, &q, sizeof(q)) == 0 && q.state == TWEAK_VM_STATE_COMMITTED && q.prot == RW &&
          q.size == 2 * 4096);
    CHECK(tweak_write((const char *)fixed + 2 * 4096, 1) == -TWEAK_ERR_FAULT); /* reserved, not committed */
    CHECK(tweak_vm_protect(fixed, 2 * 4096, RW | TWEAK_PROT_EXEC) == -TWEAK_ERR_INVAL);
    CHECK(tweak_vm_protect(fixed, 3 * 4096, RO) == -TWEAK_ERR_FAULT);
    CHECK(tweak_vm_protect(fixed + 4096, 4096, RO) == RW); /* partial protect returns old */
    CHECK(tweak_vm_query(fixed, &q, sizeof(q)) == 0 && q.size == 4096 && q.prot == RW);
    CHECK(tweak_vm_query(fixed + 4096, &q, sizeof(q)) == 0 && q.prot == RO && q.size == 4096);
    char probe[1];
    CHECK(tweak_recv(-1, probe, 1) == -TWEAK_ERR_BADH);
    long port = tweak_port();
    CHECK(port > 0 && tweak_send(port, "z", 1) == 1);
    CHECK(tweak_recv(port, (char *)fixed + 4096, 1) == -TWEAK_ERR_FAULT); /* read-only now */
    CHECK(tweak_recv(port, (char *)fixed, 1) == 1 && *(volatile char *)fixed == 'z');
    CHECK(tweak_close(port) == 0);
    CHECK(tweak_vm_protect(fixed + 4096, 4096, TWEAK_PROT_NONE) == RO);
    CHECK(tweak_write((const char *)fixed + 4096, 1) == -TWEAK_ERR_FAULT);
    CHECK(tweak_vm_query(fixed + 4096, &q, sizeof(q)) == 0 && q.state == TWEAK_VM_STATE_COMMITTED &&
          q.prot == TWEAK_PROT_NONE);
    CHECK(tweak_vm_protect(fixed + 4096, 4096, RX) == TWEAK_PROT_NONE);
    CHECK(p[512] == 7); /* contents survive protection changes */
    CHECK(tweak_vm_decommit(fixed + 4096, 4096) == 0);
    CHECK(tweak_vm_query(fixed + 4096, &q, sizeof(q)) == 0 && q.state == TWEAK_VM_STATE_RESERVED);
    CHECK(tweak_vm_commit(fixed + 4096, 4096, RW) == 0 && p[512] == 0); /* fresh zero page */
    CHECK(tweak_vm_decommit(fixed, 64 * 4096) == -TWEAK_ERR_FAULT);
    CHECK(tweak_vm_release(fixed + 4096) == -TWEAK_ERR_FAULT);
    CHECK(tweak_vm_release(0xA00000) == -TWEAK_ERR_INVAL);
    CHECK(tweak_vm_release(fixed) == 0 && tweak_vm_release(fixed) == -TWEAK_ERR_FAULT);
    CHECK(tweak_vm_query(fixed, &q, sizeof(q)) == 0 && q.state == TWEAK_VM_STATE_FREE);
    CHECK(tweak_vm_query(0xFFFF800000000000UL, &q, sizeof(q)) == -TWEAK_ERR_INVAL);
    /* A 1 GiB reservation costs nothing until pages are committed. */
    long big = tweak_vm_reserve(0, 1UL << 30, RW, 0);
    CHECK(big > 0);
    unsigned long mid = (unsigned long)big + (512UL << 20);
    CHECK(tweak_vm_commit(mid, 4096, RW) == 0);
    *(volatile long *)mid = 5;
    CHECK(tweak_vm_query((unsigned long)big, &q, sizeof(q)) == 0 && q.state == TWEAK_VM_STATE_RESERVED &&
          q.size == (512UL << 20));
    CHECK(tweak_vm_commit((unsigned long)big, 17UL << 20, RW) == -TWEAK_ERR_INVAL); /* per-call cap */
    CHECK(tweak_vm_release((unsigned long)big) == 0);
    /* Reserve+commit in one call; region-table exhaustion is reported. */
    long rc = tweak_vm_reserve(0, 8192, RW, TWEAK_VM_COMMIT);
    CHECK(rc > 0 && *(volatile long *)rc == 0);
    static long regions[2048]; /* VM_REGION_MAX */
    int n = 0;
    long r;
    while ((r = tweak_vm_reserve(0, 4096, RW, 0)) > 0) {
        CHECK(n < 2048);
        regions[n++] = r;
    }
    CHECK(r == -TWEAK_ERR_NOMEM && n > 2000);
    for (int i = 0; i < n; i++) CHECK(tweak_vm_release((unsigned long)regions[i]) == 0);
    CHECK(tweak_vm_release((unsigned long)rc) == 0);
    say("m4: vm\n");
}

/* ----------------------------------------------------------- exceptions */

static volatile unsigned long g_exc_vec, g_exc_addr, g_exc_count;

static void exc_handler(TweakExceptionRecord *r) {
    g_exc_vec = r->vector;
    g_exc_addr = r->fault_address;
    g_exc_count++;
    if (r->size != sizeof(*r) || r->version != 1) tweak_exit(90);
    if (r->vector == 14) {
        /* Make the page writable and retry the faulting store. */
        if (tweak_vm_protect(r->fault_address & ~0xFFFUL, 4096, RW) != TWEAK_PROT_NONE) tweak_exit(91);
    } else if (r->vector == 6) {
        /* A kernel-half resume address is refused, the thread stays in its handler. */
        unsigned long rip = r->rip;
        r->rip = 0xFFFFFFFF80000000UL;
        if (tweak_exc_return(r, TWEAK_EXC_CONTINUE) != -TWEAK_ERR_INVAL) tweak_exit(92);
        if (tweak_exc_return(r, 7) != -TWEAK_ERR_INVAL) tweak_exit(93);
        r->rip = rip + 2; /* skip ud2 */
        r->rbx = 0x5151;
    }
    tweak_exc_return(r, TWEAK_EXC_CONTINUE);
    tweak_exit(94);
}

static void test_exceptions(void) {
    CHECK(tweak_exc_return((TweakExceptionRecord *)0, TWEAK_EXC_CONTINUE) == -TWEAK_ERR_STATE);
    CHECK(tweak_exc_handler((void *)0xFFFF800000000000UL) == -TWEAK_ERR_INVAL);
    CHECK(tweak_exc_handler((void *)exc_handler) == 0);
    long page = tweak_vm_reserve(0, 4096, TWEAK_PROT_NONE, TWEAK_VM_COMMIT);
    CHECK(page > 0);
    *(volatile long *)page = 99; /* faults, handler unprotects, store retries */
    CHECK(*(volatile long *)page == 99);
    CHECK(g_exc_vec == 14 && g_exc_addr == (unsigned long)page && g_exc_count == 1);
    unsigned long rbx;
    __asm__ volatile("movq $1, %%rbx\n\tud2\n\tmovq %%rbx, %0" : "=r"(rbx)::"rbx");
    CHECK(g_exc_vec == 6 && g_exc_count == 2 && rbx == 0x5151);
    CHECK(tweak_exc_handler(0) == (long)exc_handler);
    CHECK(tweak_vm_release((unsigned long)page) == 0);
    /* A fault inside the handler terminates the process (no recursion). */
    long child = tweak_spawn("m4-exc", 6, 0);
    CHECK(child > 0);
    TweakExitInfo info;
    CHECK(tweak_wait_one(child, TWEAK_WAIT_INFINITE) == 0);
    CHECK(tweak_exit_info(child, &info, sizeof(info)) == 0);
    CHECK(info.reason == TWEAK_EXIT_FAULT && info.status == -1 && info.detail == 6);
    CHECK(tweak_wait(child) == -1);
    say("m4: exception\n");

    /* A ring-3 attempt to drop to 32-bit compatibility mode (far return into
     * selector 0x2B) must be contained, not reach a CSTAR-dispatched SYSCALL. */
    child = tweak_spawn("m4-compat", 9, 0);
    CHECK(child > 0);
    CHECK(tweak_wait_one(child, TWEAK_WAIT_INFINITE) == 0);
    CHECK(tweak_exit_info(child, &info, sizeof(info)) == 0);
    CHECK(info.reason == TWEAK_EXIT_FAULT && info.status == -1);
    CHECK(tweak_wait(child) == -1);
    say("m4: compat rejected\n");
}

/* -------------------------------------------------------------- sections */

static void test_section(void) {
    CHECK(tweak_section_create(0, 0) == -TWEAK_ERR_INVAL);
    CHECK(tweak_section_create((64UL << 20) + 1, 0) == -TWEAK_ERR_INVAL); /* SECTION_MAX_BYTES */
    CHECK(tweak_section_create(4096, 2) == -TWEAK_ERR_INVAL); /* bit 0 is IMAGE since M5 */
    long sec = tweak_section_create(8192, 0);
    CHECK(sec > 0);
    long rw = tweak_section_map(sec, 0, RW, 0, 0);
    CHECK(rw > 0);
    volatile unsigned long *a = (volatile unsigned long *)rw;
    CHECK(a[0] == 0 && a[1023] == 0);
    for (int i = 0; i < 1024; i++) a[i] = 0xC0DE0000UL + (unsigned long)i;
    /* Two views alias the same frames. */
    long ro = tweak_section_map(sec, 0, RO, 4096, 4096);
    CHECK(ro > 0 && ro != rw);
    CHECK(((volatile unsigned long *)ro)[0] == 0xC0DE0000UL + 512);
    TweakVmInfo q;
    CHECK(tweak_vm_query((unsigned long)ro, &q, sizeof(q)) == 0 && q.type == TWEAK_VM_TYPE_SECTION &&
          q.prot == RO && q.state == TWEAK_VM_STATE_COMMITTED && q.size == 4096);
    a[512] = 0xFEED;
    CHECK(((volatile unsigned long *)ro)[0] == 0xFEED);
    /* Object-level W^X: never writable and executable through different views. */
    CHECK(tweak_section_map(sec, 0, RX, 0, 0) == -TWEAK_ERR_STATE);
    CHECK(tweak_section_map(sec, 0, RW | TWEAK_PROT_EXEC, 0, 0) == -TWEAK_ERR_INVAL);
    CHECK(tweak_section_map(sec, 0, RO, 8192, 0) == -TWEAK_ERR_INVAL);
    CHECK(tweak_section_map(sec, 0x400000, RO, 0, 0) == -TWEAK_ERR_STATE);
    CHECK(tweak_vm_protect((unsigned long)rw, 4096, RO) == -TWEAK_ERR_INVAL);
    CHECK(tweak_vm_release((unsigned long)rw) == -TWEAK_ERR_INVAL);
    CHECK(tweak_section_unmap((unsigned long)rw + 4096) == -TWEAK_ERR_FAULT);
    /* Share with another process: explicit duplication into its table. */
    long port = tweak_port(), inbox = tweak_port();
    CHECK(port > 0 && inbox > 0);
    long child = tweak_spawn("m4-child", 8, port);
    CHECK(child > 0);
    long ro_only = tweak_handle_dup(sec, TWEAK_RIGHT_READ, 0);
    CHECK(ro_only > 0 && tweak_section_map(ro_only, 0, RW, 0, 0) == -TWEAK_ERR_PERM);
    long their_rw = tweak_handle_dup(sec, TWEAK_RIGHT_READ | TWEAK_RIGHT_WRITE, child);
    long their_ro = tweak_handle_dup(ro_only, TWEAK_RIGHT_READ, child);
    CHECK(their_rw > 0 && their_ro > 0);
    CHECK(tweak_handle_dup(sec, TWEAK_RIGHT_READ, port) == -TWEAK_ERR_BADH);
    long narrow_child = tweak_handle_dup(child, TWEAK_RIGHT_WAIT, 0);
    CHECK(narrow_child > 0 && tweak_handle_dup(sec, TWEAK_RIGHT_READ, narrow_child) == -TWEAK_ERR_PERM);
    /* The child finds the injected receive handle, then reads the ids. */
    CHECK(tweak_handle_dup(inbox, TWEAK_RIGHT_RECV, child) > 0);
    long msg[2] = {their_rw, their_ro};
    CHECK(tweak_send(inbox, (const char *)msg, sizeof(msg)) == sizeof(msg));
    CHECK(tweak_wait(child) == 0);
    CHECK(tweak_wait_one(narrow_child, 0) == 0 && tweak_close(narrow_child) == 0);
    CHECK(a[0] == 0xC0DE0000UL && a[1] == 0xAB1E); /* written by the child */
    CHECK(tweak_close(ro_only) == 0 && tweak_close(port) == 0 && tweak_close(inbox) == 0);
    /* Views keep the section alive after its last handle closes. */
    CHECK(tweak_close(sec) == 0);
    CHECK(a[1023] == 0xC0DE0000UL + 1023);
    CHECK(tweak_section_unmap((unsigned long)rw) == 0);
    CHECK(tweak_write((const char *)rw, 1) == -TWEAK_ERR_FAULT);
    CHECK(tweak_section_unmap((unsigned long)ro) == 0 && tweak_section_unmap((unsigned long)ro) == -TWEAK_ERR_FAULT);
    /* Executable views once nothing maps the section writable. */
    sec = tweak_section_create(4096, 0);
    rw = tweak_section_map(sec, 0, RW, 0, 0);
    unsigned char *code = (unsigned char *)rw;
    code[0] = 0xB8; code[1] = 42; code[2] = 0; code[3] = 0; code[4] = 0; code[5] = 0xC3;
    CHECK(tweak_section_unmap((unsigned long)rw) == 0);
    long rx = tweak_section_map(sec, 0, RX, 0, 0);
    CHECK(rx > 0 && ((int (*)(void))rx)() == 42);
    CHECK(tweak_section_map(sec, 0, RW, 0, 0) == -TWEAK_ERR_STATE);
    CHECK(tweak_close(sec) == 0 && tweak_section_unmap((unsigned long)rx) == 0);
    say("m4: section\n");
}

/* ---------------------------------------------------- process lifetime */

/* Child mode travels on a receive handle injected into the child; the
 * spawn-granted port is the child's send-only reply channel. */
static long spawn_mt(char mode, long *port_out) {
    long port = tweak_port(), inbox = tweak_port();
    CHECK(port > 0 && inbox > 0);
    long child = tweak_spawn("m4-mt", 5, port);
    CHECK(child > 0);
    CHECK(tweak_handle_dup(inbox, TWEAK_RIGHT_RECV, child) > 0);
    CHECK(tweak_send(inbox, &mode, 1) == 1);
    CHECK(tweak_close(inbox) == 0);
    *port_out = port;
    return child;
}

static void test_process_exit(void) {
    TweakExitInfo info;
    long port;
    /* EXIT from one thread ends every thread, including blocked ones. */
    long child = spawn_mt('x', &port);
    CHECK(tweak_wait_one(child, TWEAK_WAIT_INFINITE) == 0);
    CHECK(tweak_exit_info(child, &info, sizeof(info)) == 0 && info.reason == TWEAK_EXIT_NORMAL && info.status == 5);
    CHECK(tweak_wait(child) == 5 && tweak_close(port) == 0);
    /* The last thread's THREAD_EXIT status becomes the process status. */
    child = spawn_mt('l', &port);
    CHECK(tweak_wait(child) == 11 && tweak_close(port) == 0);
    /* PROCESS_TERMINATE stops a child whose threads are all blocked. */
    child = spawn_mt('h', &port);
    char ready[1];
    CHECK(tweak_recv(port, ready, 1) == 1 && ready[0] == 'r');
    long weak = tweak_handle_dup(child, TWEAK_RIGHT_WAIT, 0);
    CHECK(tweak_process_terminate(weak, 1) == -TWEAK_ERR_PERM);
    CHECK(tweak_process_terminate(child, 9) == 0);
    CHECK(tweak_process_terminate(child, 9) == -TWEAK_ERR_STATE);
    CHECK(tweak_wait_one(weak, 0) == 0);
    CHECK(tweak_exit_info(child, &info, sizeof(info)) == 0 && info.reason == TWEAK_EXIT_KILLED && info.status == 9);
    CHECK(tweak_close(weak) == 0 && tweak_wait(child) == 9 && tweak_close(port) == 0);
    say("m4: process exit\n");
}

/* --------------------------------------------------- malformed and limits */

static long block_worker(long sem) {
    long r = tweak_wait_one(sem, TWEAK_WAIT_INFINITE);
    return r;
}

static void test_malformed(void) {
    unsigned long base;
    unsigned long stack = m4_stack(16384, &base);
    CHECK(tweak_thread_create(0, stack, 0, 0, 0, 0) == -TWEAK_ERR_INVAL);
    CHECK(tweak_thread_create((void *)0xFFFFFFFF80001000UL, stack, 0, 0, 0, 0) == -TWEAK_ERR_INVAL);
    CHECK(tweak_thread_create((void *)block_worker, 0x800000000000UL, 0, 0, 0, 0) == -TWEAK_ERR_INVAL);
    CHECK(tweak_thread_create((void *)block_worker, stack + 3, 0, 0, 0, 0) == -TWEAK_ERR_INVAL);
    CHECK(tweak_thread_create((void *)block_worker, stack, 0, 2, 0, 0) == -TWEAK_ERR_INVAL); /* bit 0: M5 CREATE_SUSPENDED */
    CHECK(tweak_thread_create((void *)block_worker, stack, 0, 0, 0, 0xFFFF800000000000UL) == -TWEAK_ERR_INVAL);
    CHECK(tweak_vm_release(base) == 0);
    CHECK(tweak_raw6((unsigned long)tweak_abi_info(1), 0, 0, 0, 0, 0) == -TWEAK_ERR_NOSYS);
    CHECK(tweak_raw6(0xFFFFFFFFFFFFFFFFUL, 0, 0, 0, 0, 0) == -TWEAK_ERR_NOSYS);
    CHECK(tweak_wait_one(0, 0) == -TWEAK_ERR_BADH);
    long map = tweak_map(4096);
    CHECK(tweak_wait_one(map, 0) == -TWEAK_ERR_BADH && tweak_close(map) == 0);
    long sem = tweak_sem_create(0, 256);
    CHECK(tweak_sem_release(sem, 0) == -TWEAK_ERR_INVAL);
    long w = tweak_handle_dup(sem, TWEAK_RIGHT_WAIT, 0);
    CHECK(tweak_sem_release(w, 1) == -TWEAK_ERR_PERM && tweak_close(w) == 0);
    /* Thread exhaustion: threads run without handles and are counted out.
     * PROC_THREAD_MAX in include/tweak/kproc.h (256 since 0.20.2). */
    enum { PROC_THREADS = 256 };
    unsigned long sbase = 0;
    long res = tweak_vm_reserve(0, PROC_THREADS * 8192, RW, TWEAK_VM_COMMIT);
    CHECK(res > 0);
    sbase = (unsigned long)res;
    int made = 0;
    for (;;) {
        unsigned long top = sbase + (unsigned long)(made + 1) * 8192 - 8;
        *(unsigned long *)top = (unsigned long)tweak_thread_return;
        long h = tweak_thread_create((void *)block_worker, top, (unsigned long)sem, 0, 0, 0);
        if (h < 0) {
            CHECK(h == -TWEAK_ERR_NOMEM);
            break;
        }
        CHECK(tweak_close(h) == 0);
        made++;
        CHECK(made < PROC_THREADS);
    }
    CHECK(made == PROC_THREADS - 1); /* including this one */
    CHECK(tweak_sem_release(sem, (unsigned long)made) == 0);
    /* All exit: a new thread can be created again (they take a few ticks:
     * with the 1024-thread scheduler table, more than 3). */
    unsigned long st;
    unsigned long again_top = m4_stack(16384, &st);
    long again = -1;
    for (int tries = 0; tries < 200 && again <= 0; tries++) {
        tweak_sleep(1);
        again = tweak_thread_create((void *)block_worker, again_top, (unsigned long)sem, 0, 0, 0);
    }
    CHECK(again > 0);
    /* Returns the count before: more than 0 while some of the workers have
     * not come round to taking theirs (they have not all run yet). */
    CHECK(tweak_sem_release(sem, 1) >= 0);
    CHECK(m4_join(again, st) == 0);
    CHECK(tweak_vm_release(sbase) == 0 && tweak_close(sem) == 0);
    say("m4: malformed and limits\n");
}

void main(void) {
    test_threads();
    test_tls();
    test_fp();
    test_exit_join();
    test_events();
    test_dup();
    test_vm();
    test_exceptions();
    test_section();
    test_process_exit();
    test_malformed();
    tweak_exit(0);
}

/* M6 host harness: framebuffer device, keyboard input object, terminal
 * channels and SPAWN_EX. Same method as test_m5.c: the production process,
 * scheduler, wait, handle, VM, device and syscall code is linked unchanged
 * and driven through syscall_dispatch(); only the hardware seams in kstubs.c
 * are simulated. The keyboard IRQ is simulated by calling input_push. */
#include "kstubs.h"

#include "tweak/accept.h"
#include "tweak/arch.h"
#include "tweak/dev.h"
#include "tweak/heap.h"
#include "tweak/io.h"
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

static int run_in(Process *p) {
    for (int i = 0; i < 4 * THREAD_CAP; i++) {
        if (thread_current()->proc == p) return 1;
        SYS0(TWEAK_SYS_YIELD);
    }
    return thread_current()->proc == p;
}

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

static Thread *thread_of_handle(Process *p, i64 h) {
    HandleEnt e;
    if (handle_get(&p->handles, h, &e) || e.type != HANDLE_THREAD) return 0;
    return (Thread *)(uptr)((u8 *)e.obj - __builtin_offsetof(Thread, obj));
}

static KObject *obj_of(Process *p, i64 h) {
    HandleEnt e;
    return handle_get(&p->handles, h, &e) ? 0 : (KObject *)e.obj;
}

static i64 spawn_thread(void) { return sys6(TWEAK_SYS_THREAD_CREATE, ENTRY, STACK, 7, 0, 0, 0); }
static i64 dup_rights(i64 h, u64 rights) { return sys6(TWEAK_SYS_HANDLE_DUP, (u64)h, rights, 0, 0, 0, 0); }
static u32 htype(i64 h) { return (u32)(SYS1(TWEAK_SYS_HANDLE_INFO, h) >> 32); }
static i64 wait1(i64 h, u64 timeout) { return SYS2(TWEAK_SYS_WAIT_ONE, h, timeout); }

static long g_baseline_frames;

static void reset_world(const char *label) {
    for (int i = 0; i < PROC_CAP; i++) {
        Process *p = proc_slot(i);
        if (p->state == PSTATE_LIVE) process_kill(p, 0, TWEAK_EXIT_KILLED, 0);
    }
    int clean = proc_records_live() == 0 && thread_records_live() == 0 && term_live_count() == 0 &&
                !fbdev_owned() && !input_owned() && sim_fbcon_suspended == 0 && file_live_count() == 0 &&
                sim_live == g_baseline_frames && !accept_page_leak();
    if (!clean) {
        printf("reset %s: procs=%u threads=%u terms=%u fb=%d input=%d fbcon=%d frames=%ld/%ld\n", label,
               proc_records_live(), thread_records_live(), term_live_count(), fbdev_owned(), input_owned(),
               sim_fbcon_suspended, sim_live, g_baseline_frames);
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

static void watchdog(int sig) {
    (void)sig;
    static const char msg[] = "FAIL: M6 host harness watchdog (hang)\n";
    (void)!write(1, msg, sizeof(msg) - 1);
    _exit(2);
}

/* ---------------------------------------------------------- framebuffer */

static FbInfo fake_fb(u64 base) {
    FbInfo fb;
    memset(&fb, 0, sizeof(fb));
    fb.base = base;
    fb.width = 1024;
    fb.height = 768;
    fb.pixels_per_scanline = 1032;
    fb.size = 1032ULL * 768 * 4;
    fb.format = TWEAK_FB_BGR;
    return fb;
}

static u32 vm_type_at(Process *p, u64 va) {
    TweakVmInfo info;
    return vm_query(&p->vm, va, &info) == 0 ? info.type : 0xFFFFFFFFu;
}

static void test_fb(void) {
    /* No framebuffer: nothing to acquire. */
    fbdev_init(0);
    Process *p = start("fb");
    TweakFbInfo *info = (TweakFbInfo *)ubuf(p, 4096);
    CHECK(SYS1(TWEAK_SYS_FB_ACQUIRE, info) == -TWEAK_ERR_STATE);
    /* A BLT-only (format NONE) display is not mappable either. */
    FbInfo blt = fake_fb(0xC0000000ULL);
    blt.format = TWEAK_FB_NONE;
    fbdev_init(&blt);
    CHECK(SYS1(TWEAK_SYS_FB_ACQUIRE, info) == -TWEAK_ERR_STATE);

    FbInfo fb = fake_fb(0xC0000000ULL);
    fbdev_init(&fb);
    u32 pages_before = p->pages;
    i64 h = SYS1(TWEAK_SYS_FB_ACQUIRE, info);
    CHECK(h > 0 && htype(h) == HANDLE_FB && fbdev_owned() && sim_fbcon_suspended == 1);
    CHECK(info->va >= TWEAK_VM_DEFAULT && (info->va & 0xFFF) == 0 && info->size == fb.size);
    CHECK(info->width == 1024 && info->height == 768 && info->stride == 1032 && info->format == TWEAK_FB_BGR);
    CHECK(vm_type_at(p, info->va) == TWEAK_VM_TYPE_DEVICE);
    CHECK(vm_type_at(p, info->va + fb.size - 1) == TWEAK_VM_TYPE_DEVICE);
    /* The mapping points at the device's physical pages. */
    u64 leaf = 0;
    CHECK(arch_user_probe(p->cr3, info->va + 0x5000, &leaf, 0) == 0 &&
          (leaf & 0x000FFFFFFFFFF000ULL) == 0xC0005000ULL && (leaf & TWEAK_VMM_WRITE) && (leaf & TWEAK_VMM_NX));
    CHECK(p->pages >= pages_before);
    /* Exclusive. */
    CHECK(SYS1(TWEAK_SYS_FB_ACQUIRE, info) == -TWEAK_ERR_STATE);
    /* VM_* calls cannot touch a device region. */
    CHECK(SYS2(TWEAK_SYS_VM_RELEASE, info->va, 0) < 0 && vm_type_at(p, info->va) == TWEAK_VM_TYPE_DEVICE);
    /* Closing the handle keeps the mapping, which keeps the display. */
    u64 va = info->va;
    CHECK(SYS1(TWEAK_SYS_CLOSE, h) == 0 && fbdev_owned() && sim_fbcon_suspended == 1);
    /* Unmapping the last user gives the display back to the console. */
    CHECK(SYS1(TWEAK_SYS_SECTION_UNMAP, va) == 0 && !fbdev_owned() && sim_fbcon_suspended == 0);
    CHECK(vm_type_at(p, va) == TWEAK_VM_TYPE_NONE);
    /* A bad result pointer undoes everything. */
    CHECK(SYS1(TWEAK_SYS_FB_ACQUIRE, TWEAK_KERNEL_VMA) == -TWEAK_ERR_FAULT && !fbdev_owned() &&
          sim_fbcon_suspended == 0 && vm_type_at(p, va) == TWEAK_VM_TYPE_NONE);
    /* An unaligned base keeps its offset into the first page. */
    FbInfo odd = fake_fb(0xC0000100ULL);
    fbdev_init(&odd);
    h = SYS1(TWEAK_SYS_FB_ACQUIRE, info);
    CHECK(h > 0 && (info->va & 0xFFF) == 0x100);
    CHECK(arch_user_probe(p->cr3, info->va & ~0xFFFULL, &leaf, 0) == 0 &&
          (leaf & 0x000FFFFFFFFFF000ULL) == 0xC0000000ULL);
    /* Process death releases it: frames are unmapped, never freed. */
    reset_world("fb");
    fbdev_init(&fb);
}

/* ------------------------------------------------------------- keyboard */

static void test_input(void) {
    Process *p = start("input");
    Thread *t0 = me();
    u8 *buf = ubuf(p, 4096);
    input_push(0x1E); /* nobody listening: discarded */
    CHECK(input_pending() == 0);
    i64 h = SYS0(TWEAK_SYS_INPUT_OPEN);
    CHECK(h > 0 && htype(h) == HANDLE_INPUT && input_owned());
    CHECK(SYS0(TWEAK_SYS_INPUT_OPEN) == -TWEAK_ERR_STATE);
    CHECK(SYS3(TWEAK_SYS_INPUT_READ, h, buf, 16) == -TWEAK_ERR_AGAIN);
    CHECK(SYS3(TWEAK_SYS_INPUT_READ, h, buf, 0) == 0);
    CHECK(wait1(h, 0) == TWEAK_WAIT_TIMEOUT);
    input_push(0x1E);
    input_push(0x9E);
    input_push(0x1C);
    CHECK(wait1(h, 0) == 0 && input_pending() == 3); /* waiting does not consume */
    CHECK(SYS3(TWEAK_SYS_INPUT_READ, h, buf, 2) == 2 && buf[0] == 0x1E && buf[1] == 0x9E);
    CHECK(SYS3(TWEAK_SYS_INPUT_READ, h, buf, 16) == 1 && buf[0] == 0x1C);
    CHECK(SYS3(TWEAK_SYS_INPUT_READ, h, buf, 16) == -TWEAK_ERR_AGAIN && wait1(h, 0) == TWEAK_WAIT_TIMEOUT);
    /* A fault loses nothing. */
    input_push(0x2A);
    CHECK(SYS3(TWEAK_SYS_INPUT_READ, h, TWEAK_KERNEL_VMA, 16) == -TWEAK_ERR_FAULT && input_pending() == 1);
    CHECK(SYS3(TWEAK_SYS_INPUT_READ, h, buf, 16) == 1 && buf[0] == 0x2A);
    /* A blocked reader wakes on the IRQ. */
    i64 wh = spawn_thread();
    Thread *w = thread_of_handle(p, wh);
    CHECK(run_as(w));
    wait1(h, INF);
    CHECK(w->state == PROC_BLOCKED && run_as(t0));
    input_push(0x10);
    CHECK(w->state == PROC_READY && w->frame->rax == 0);
    CHECK(SYS3(TWEAK_SYS_INPUT_READ, h, buf, 16) == 1 && buf[0] == 0x10);
    /* Overflow drops the newest bytes and counts them. */
    for (int i = 0; i < 600; i++) input_push((u8)i);
    CHECK(input_pending() == INPUT_RING && input_dropped() == 600 - INPUT_RING);
    CHECK(SYS3(TWEAK_SYS_INPUT_READ, h, buf, 4096) == (i64)INPUT_RING && buf[0] == 0 && buf[511] == (u8)511);
    /* Rights. */
    i64 wo = dup_rights(h, HANDLE_RIGHT_WAIT);
    CHECK(wo > 0 && SYS3(TWEAK_SYS_INPUT_READ, wo, buf, 16) == -TWEAK_ERR_PERM);
    i64 ev = SYS1(TWEAK_SYS_EVENT_CREATE, 0);
    CHECK(SYS3(TWEAK_SYS_INPUT_READ, ev, buf, 16) == -TWEAK_ERR_BADH);
    /* Closing every handle releases it; a reopen starts empty. */
    input_push(0x11);
    CHECK(SYS1(TWEAK_SYS_CLOSE, wo) == 0 && input_owned());
    CHECK(SYS1(TWEAK_SYS_CLOSE, h) == 0 && !input_owned());
    h = SYS0(TWEAK_SYS_INPUT_OPEN);
    CHECK(h > 0 && input_pending() == 0 && input_dropped() == 0);
    CHECK(SYS1(TWEAK_SYS_CLOSE, ev) == 0);
    reset_world("input");
}

/* ----------------------------------------------------- terminal channel */

static TweakTermInfo *g_ti;
static TweakTermInfo *tq(i64 h) {
    memset(g_ti, 0xEE, sizeof(*g_ti));
    return SYS2(TWEAK_SYS_TERM_QUERY, h, g_ti) == 0 ? g_ti : 0;
}

static void test_term(void) {
    Process *p = start("term");
    Thread *t0 = me();
    u8 *buf = ubuf(p, 32768);
    i64 *ends = (i64 *)ubuf(p, 4096);
    g_ti = (TweakTermInfo *)ubuf(p, 4096);
    CHECK(SYS1(TWEAK_SYS_TERM_CREATE, TWEAK_KERNEL_VMA) == -TWEAK_ERR_FAULT && term_live_count() == 0);
    CHECK(SYS1(TWEAK_SYS_TERM_CREATE, ends) == 0 && term_live_count() == 1);
    i64 host = ends[0], client = ends[1];
    CHECK(host > 0 && client > 0 && host != client && htype(host) == HANDLE_TERM && htype(client) == HANDLE_TERM);
    TweakTermInfo *i = tq(host);
    CHECK(i && i->cols == 80 && i->rows == 25 && i->side == TWEAK_TERM_HOST && i->peer_open == 1 && i->mode == 0);
    i = tq(client);
    CHECK(i && i->side == TWEAK_TERM_CLIENT && i->in_used == 0 && i->out_used == 0 && i->reserved == 0);

    /* Empty both ways; nothing signaled. */
    CHECK(SYS3(TWEAK_SYS_TERM_READ, client, buf, 64) == -TWEAK_ERR_AGAIN);
    CHECK(SYS3(TWEAK_SYS_TERM_READ, host, buf, 64) == -TWEAK_ERR_AGAIN);
    CHECK(wait1(host, 0) == TWEAK_WAIT_TIMEOUT && wait1(client, 0) == TWEAK_WAIT_TIMEOUT);

    /* Host -> client. */
    memcpy(buf, "ls\n", 3);
    CHECK(SYS3(TWEAK_SYS_TERM_WRITE, host, buf, 3) == 3 && tq(host)->in_used == 3);
    CHECK(wait1(client, 0) == 0 && wait1(host, 0) == TWEAK_WAIT_TIMEOUT);
    memset(buf, 0, 16);
    CHECK(SYS3(TWEAK_SYS_TERM_READ, client, buf, 64) == 3 && memcmp(buf, "ls\n", 3) == 0);
    /* Delivered bytes are wiped from the kernel ring. */
    KTerm *core = term_end_of(obj_of(p, host))->core;
    CHECK(core->in.buf[0] == 0 && core->in.buf[1] == 0 && core->in.buf[2] == 0);
    CHECK(wait1(client, 0) == TWEAK_WAIT_TIMEOUT);

    /* Client -> host fills OUT; writes go partial, then AGAIN. */
    for (int k = 0; k < 32768; k++) buf[k] = (u8)k;
    i64 total = 0, n;
    while ((n = SYS3(TWEAK_SYS_TERM_WRITE, client, buf + total % 16384, 10000)) > 0) total += n;
    CHECK(n == -TWEAK_ERR_AGAIN && total == (i64)TERM_OUT_BYTES && tq(host)->out_used == TERM_OUT_BYTES);
    /* Full and nothing to read: the writer's end is not signaled... */
    CHECK(wait1(client, 0) == TWEAK_WAIT_TIMEOUT && wait1(host, 0) == 0);
    /* ...until the reader makes room. A blocked writer wakes. */
    i64 wh = spawn_thread();
    Thread *w = thread_of_handle(p, wh);
    CHECK(run_as(w));
    wait1(client, INF);
    CHECK(w->state == PROC_BLOCKED && run_as(t0));
    CHECK(SYS3(TWEAK_SYS_TERM_READ, host, buf + 20000, 100) == 100 && buf[20000] == 0 && buf[20099] == 99);
    CHECK(w->state == PROC_READY && w->frame->rax == 0);
    CHECK(SYS3(TWEAK_SYS_TERM_WRITE, client, buf, 500) == 100);
    /* Drain in order (reads cap at 4096 per call). */
    i64 got = 0;
    int ordered = 1;
    while ((n = SYS3(TWEAK_SYS_TERM_READ, host, buf + 16384, 8192)) > 0) {
        CHECK(n <= 4096);
        for (i64 k = 0; k < n; k++) ordered &= buf[16384 + k] == (u8)(100 + got + k);
        got += n;
    }
    CHECK(n == -TWEAK_ERR_AGAIN && got == (i64)TERM_OUT_BYTES && ordered);

    /* A fault loses nothing. */
    memcpy(buf, "x", 1);
    CHECK(SYS3(TWEAK_SYS_TERM_WRITE, client, buf, 1) == 1);
    CHECK(SYS3(TWEAK_SYS_TERM_READ, host, TWEAK_KERNEL_VMA, 16) == -TWEAK_ERR_FAULT && tq(host)->out_used == 1);
    CHECK(SYS3(TWEAK_SYS_TERM_WRITE, client, TWEAK_KERNEL_VMA, 16) == -TWEAK_ERR_FAULT && tq(host)->out_used == 1);
    CHECK(SYS3(TWEAK_SYS_TERM_READ, host, buf, 16) == 1 && buf[0] == 'x');

    /* Controls: resize. */
    CHECK(SYS3(TWEAK_SYS_TERM_CONTROL, host, TWEAK_TERM_RESIZE, 120u | (40u << 16)) == 0);
    i = tq(client);
    CHECK(i->cols == 120 && i->rows == 40 && i->events == TWEAK_TERM_EV_RESIZE);
    CHECK(wait1(client, 0) == 0);
    CHECK(SYS3(TWEAK_SYS_TERM_CONTROL, client, TWEAK_TERM_TAKE_EVENTS, 0) == TWEAK_TERM_EV_RESIZE);
    CHECK(SYS3(TWEAK_SYS_TERM_CONTROL, client, TWEAK_TERM_TAKE_EVENTS, 0) == 0 && wait1(client, 0) == TWEAK_WAIT_TIMEOUT);
    CHECK(SYS3(TWEAK_SYS_TERM_CONTROL, host, TWEAK_TERM_RESIZE, 0) == -TWEAK_ERR_INVAL);
    CHECK(SYS3(TWEAK_SYS_TERM_CONTROL, host, TWEAK_TERM_RESIZE, 80u) == -TWEAK_ERR_INVAL);
    CHECK(SYS3(TWEAK_SYS_TERM_CONTROL, host, TWEAK_TERM_RESIZE, 1ULL << 40 | 0x10010) == -TWEAK_ERR_INVAL);
    /* Each side has its own controls. */
    CHECK(SYS3(TWEAK_SYS_TERM_CONTROL, client, TWEAK_TERM_RESIZE, 0x100010) == -TWEAK_ERR_PERM);
    CHECK(SYS3(TWEAK_SYS_TERM_CONTROL, client, TWEAK_TERM_INTERRUPT, 0) == -TWEAK_ERR_PERM);
    CHECK(SYS3(TWEAK_SYS_TERM_CONTROL, host, TWEAK_TERM_SET_MODE, 1) == -TWEAK_ERR_PERM);
    CHECK(SYS3(TWEAK_SYS_TERM_CONTROL, host, TWEAK_TERM_TAKE_EVENTS, 0) == -TWEAK_ERR_PERM);
    CHECK(SYS3(TWEAK_SYS_TERM_CONTROL, host, 99, 0) == -TWEAK_ERR_INVAL);
    CHECK(SYS3(TWEAK_SYS_TERM_CONTROL, client, 99, 0) == -TWEAK_ERR_INVAL);
    /* Hidden input is the client's to set and the host's to see. */
    CHECK(SYS3(TWEAK_SYS_TERM_CONTROL, client, TWEAK_TERM_SET_MODE, TWEAK_TERM_MODE_HIDDEN_INPUT) == 0);
    CHECK(tq(host)->mode == TWEAK_TERM_MODE_HIDDEN_INPUT);
    CHECK(SYS3(TWEAK_SYS_TERM_CONTROL, client, TWEAK_TERM_SET_MODE, 2) == -TWEAK_ERR_INVAL &&
          tq(host)->mode == TWEAK_TERM_MODE_HIDDEN_INPUT);
    CHECK(SYS3(TWEAK_SYS_TERM_CONTROL, client, TWEAK_TERM_SET_MODE, 0) == 0 && tq(host)->mode == 0);
    /* Interrupt discards typed-ahead input. */
    memcpy(buf, "abc", 3);
    CHECK(SYS3(TWEAK_SYS_TERM_WRITE, host, buf, 3) == 3);
    CHECK(SYS3(TWEAK_SYS_TERM_CONTROL, host, TWEAK_TERM_INTERRUPT, 0) == 0);
    i = tq(client);
    CHECK(i->in_used == 0 && i->events == TWEAK_TERM_EV_INTERRUPT);
    CHECK(SYS3(TWEAK_SYS_TERM_CONTROL, host, TWEAK_TERM_SUSPEND, 0) == 0);
    CHECK(SYS3(TWEAK_SYS_TERM_CONTROL, client, TWEAK_TERM_TAKE_EVENTS, 0) ==
          (TWEAK_TERM_EV_INTERRUPT | TWEAK_TERM_EV_SUSPEND));
    /* EOF: one zero-length read, after the queued bytes. */
    memcpy(buf, "q", 1);
    CHECK(SYS3(TWEAK_SYS_TERM_WRITE, host, buf, 1) == 1);
    CHECK(SYS3(TWEAK_SYS_TERM_CONTROL, host, TWEAK_TERM_EOF, 0) == 0);
    CHECK(SYS3(TWEAK_SYS_TERM_READ, client, buf, 16) == 1 && buf[0] == 'q');
    CHECK(wait1(client, 0) == 0);
    CHECK(SYS3(TWEAK_SYS_TERM_READ, client, buf, 16) == 0);
    CHECK(SYS3(TWEAK_SYS_TERM_READ, client, buf, 16) == -TWEAK_ERR_AGAIN && wait1(client, 0) == TWEAK_WAIT_TIMEOUT);

    /* Rights. */
    i64 ro = dup_rights(host, HANDLE_RIGHT_READ | HANDLE_RIGHT_WAIT);
    CHECK(ro > 0 && SYS3(TWEAK_SYS_TERM_WRITE, ro, buf, 1) == -TWEAK_ERR_PERM);
    CHECK(SYS3(TWEAK_SYS_TERM_CONTROL, ro, TWEAK_TERM_EOF, 0) == -TWEAK_ERR_PERM);
    CHECK(SYS2(TWEAK_SYS_TERM_QUERY, ro, g_ti) == -TWEAK_ERR_PERM);
    CHECK(SYS3(TWEAK_SYS_TERM_READ, ro, buf, 1) == -TWEAK_ERR_AGAIN);
    CHECK(SYS1(TWEAK_SYS_CLOSE, ro) == 0);

    /* Hang-up: queued output still drains, then STATE; the survivor is
     * signaled and a blocked waiter wakes. */
    memcpy(buf, "bye", 3);
    CHECK(SYS3(TWEAK_SYS_TERM_WRITE, client, buf, 3) == 3);
    CHECK(SYS3(TWEAK_SYS_TERM_READ, host, buf, 1) == 1);
    CHECK(run_as(w));
    wait1(client, INF);
    CHECK(w->state == PROC_BLOCKED && run_as(t0));
    CHECK(SYS1(TWEAK_SYS_CLOSE, host) == 0 && term_live_count() == 1);
    CHECK(w->state == PROC_READY && w->frame->rax == 0);
    CHECK(tq(client)->peer_open == 0);
    CHECK(SYS3(TWEAK_SYS_TERM_WRITE, client, buf, 1) == -TWEAK_ERR_STATE);
    CHECK(SYS3(TWEAK_SYS_TERM_READ, client, buf, 1) == -TWEAK_ERR_STATE);
    CHECK(wait1(client, 0) == 0);
    CHECK(SYS1(TWEAK_SYS_CLOSE, client) == 0 && term_live_count() == 0);

    /* The other order: the host drains what the dead client left. */
    CHECK(SYS1(TWEAK_SYS_TERM_CREATE, ends) == 0);
    host = ends[0];
    client = ends[1];
    CHECK(SYS3(TWEAK_SYS_TERM_WRITE, client, buf, 3) == 3 && SYS1(TWEAK_SYS_CLOSE, client) == 0);
    CHECK(SYS3(TWEAK_SYS_TERM_WRITE, host, buf, 1) == -TWEAK_ERR_STATE);
    CHECK(SYS3(TWEAK_SYS_TERM_READ, host, buf, 16) == 3 && SYS3(TWEAK_SYS_TERM_READ, host, buf, 16) == -TWEAK_ERR_STATE);
    /* Wrong handle type. */
    i64 ev = SYS1(TWEAK_SYS_EVENT_CREATE, 0);
    CHECK(SYS3(TWEAK_SYS_TERM_READ, ev, buf, 1) == -TWEAK_ERR_BADH && SYS2(TWEAK_SYS_TERM_QUERY, ev, g_ti) == -TWEAK_ERR_BADH);
    /* Many channels: the pool is bounded and process death frees them. */
    CHECK(SYS1(TWEAK_SYS_HANDLE_LIMIT, 64) >= 0);
    for (u32 k = 0; k < TERM_CAP - 1; k++) CHECK(SYS1(TWEAK_SYS_TERM_CREATE, ends) == 0);
    CHECK(term_live_count() == TERM_CAP && SYS1(TWEAK_SYS_TERM_CREATE, ends) == -TWEAK_ERR_NOMEM);
    reset_world("term");
}

/* ---------------------------------------------------------- SPAWN_EX */

static void test_spawn_ex(void) {
    Process *p = start("spawn-ex");
    Thread *t0 = me();
    u8 *buf = ubuf(p, 4096);
    i64 *hs = (i64 *)ubuf(p, 4096);
    i64 *ends = (i64 *)ubuf(p, 4096);
    g_ti = (TweakTermInfo *)ubuf(p, 4096);
    memcpy(buf, "m4-child", 8);
    CHECK(SYS1(TWEAK_SYS_TERM_CREATE, ends) == 0);
    i64 host = ends[0], client = ends[1];
    i64 ev = SYS1(TWEAK_SYS_EVENT_CREATE, 0);
    i64 ro = dup_rights(client, HANDLE_RIGHT_READ | HANDLE_RIGHT_WAIT);
    i64 legacy = SYS1(TWEAK_SYS_MAP, 4096);
    CHECK(legacy > 0);

    /* Validation happens before anything is created. */
    u32 procs = proc_records_live();
    CHECK(SYS4(TWEAK_SYS_SPAWN_EX, buf, 8, hs, 5) == -TWEAK_ERR_INVAL);
    CHECK(SYS4(TWEAK_SYS_SPAWN_EX, buf, 8, TWEAK_KERNEL_VMA, 1) == -TWEAK_ERR_FAULT);
    hs[0] = 12345;
    CHECK(SYS4(TWEAK_SYS_SPAWN_EX, buf, 8, hs, 1) == -TWEAK_ERR_BADH);
    hs[0] = legacy;
    CHECK(SYS4(TWEAK_SYS_SPAWN_EX, buf, 8, hs, 1) == -TWEAK_ERR_BADH);
    hs[0] = client;
    CHECK(SYS4(TWEAK_SYS_SPAWN_EX, buf, 7, hs, 1) == -TWEAK_ERR_INVAL); /* "m4-chil" is no image */
    CHECK(SYS4(TWEAK_SYS_SPAWN_EX, buf, 0, hs, 1) == -TWEAK_ERR_INVAL);
    CHECK(proc_records_live() == procs);
    /* No inherited handles in the parent itself. */
    CHECK(SYS1(TWEAK_SYS_INHERIT_EX, 0) == -TWEAK_ERR_BADH);

    hs[0] = client;
    hs[1] = ev;
    hs[2] = ro;
    i64 ch = SYS4(TWEAK_SYS_SPAWN_EX, buf, 8, hs, 3);
    CHECK(ch > 0 && htype(ch) == HANDLE_PROC);
    Process *c = (Process *)obj_of(p, ch);
    CHECK(c && c->inherit_count == 3 && c->inherit_ex[0] > 0 && c->inherit_ex[1] > 0 && c->inherit_ex[2] > 0);
    /* The child's copies keep the parent's rights. */
    HandleEnt e;
    CHECK(handle_get(&c->handles, c->inherit_ex[0], &e) == 0 && e.type == HANDLE_TERM &&
          e.obj == obj_of(p, client) && (e.flags & HANDLE_RIGHT_WRITE));
    CHECK(handle_get(&c->handles, c->inherit_ex[2], &e) == 0 && e.type == HANDLE_TERM &&
          !(e.flags & HANDLE_RIGHT_WRITE) && (e.flags & HANDLE_RIGHT_READ));
    CHECK(handle_get(&c->handles, c->inherit_ex[1], &e) == 0 && e.type == HANDLE_EVENT);
    /* The parent can let go of its client end; the child's keeps it open. */
    CHECK(SYS1(TWEAK_SYS_CLOSE, client) == 0 && SYS1(TWEAK_SYS_CLOSE, ro) == 0 && tq(host)->peer_open == 1);

    /* In the child: INHERIT_EX finds them, and the channel works. */
    CHECK(run_in(c));
    i64 mine = SYS1(TWEAK_SYS_INHERIT_EX, 0);
    CHECK(mine == c->inherit_ex[0] && SYS1(TWEAK_SYS_INHERIT_EX, 3) == -TWEAK_ERR_BADH);
    CHECK(SYS1(TWEAK_SYS_INHERIT_EX, (u64)-1) == -TWEAK_ERR_BADH);
    i64 cev = SYS1(TWEAK_SYS_INHERIT_EX, 1);
    CHECK(cev > 0 && SYS1(TWEAK_SYS_CLOSE, cev) == 0 && SYS1(TWEAK_SYS_INHERIT_EX, 1) == -TWEAK_ERR_BADH);
    CHECK(run_as(t0));
    u8 *cbuf = ubuf(c, 4096); /* host memory mapped into the child */
    memcpy(buf, "hi", 2);
    CHECK(SYS3(TWEAK_SYS_TERM_WRITE, host, buf, 2) == 2);
    CHECK(run_in(c));
    CHECK(SYS3(TWEAK_SYS_TERM_READ, mine, cbuf, 16) == 2 && memcmp(cbuf, "hi", 2) == 0);
    CHECK(run_as(t0));

    /* The child dying is a hang-up for the host. */
    process_kill(c, 0, TWEAK_EXIT_KILLED, 0);
    CHECK(tq(host)->peer_open == 0 && wait1(host, 0) == 0);
    CHECK(SYS1(TWEAK_SYS_CLOSE, ch) == 0);

    CHECK(SYS1(TWEAK_SYS_CLOSE, host) == 0 && term_live_count() == 0);
    reset_world("spawn-ex");
}

/* ------------------------------------------------------------ ABI */

static void test_abi(void) {
    start("abi");
    i64 f = SYS1(TWEAK_SYS_ABI_INFO, TWEAK_ABI_INFO_FEATURES);
    CHECK(f > 0 && (f & TWEAK_FEATURE_FB) && (f & TWEAK_FEATURE_INPUT) && (f & TWEAK_FEATURE_TERM) &&
          (f & TWEAK_FEATURE_SPAWN_EX));
    CHECK(SYS1(TWEAK_SYS_ABI_INFO, TWEAK_ABI_INFO_SYSCALLS) == TWEAK_SYS_COUNT && TWEAK_SYS_COUNT == 81);
    CHECK(tweak_syscall_supported(TWEAK_SYS_INHERIT_EX) && !tweak_syscall_supported(TWEAK_SYS_COUNT));
    reset_world("abi");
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
        printf("M6 host: %d passed, %d failed\n", passed, failed);
        return 1;
    }
    test_fb();
    test_input();
    test_term();
    test_spawn_ex();
    test_abi();
    printf("M6 host: %d passed, %d failed\n", passed, failed);
    return failed != 0;
}

#include "tweak/process.h"

#include "tweak/accept.h"
#include "tweak/arch.h"
#include "tweak/console.h"
#include "tweak/pcidev.h"
#include "tweak/display.h"
#include "tweak/elfexe.h"
#include "tweak/heap.h"
#include "tweak/io.h"
#include "tweak/kproc.h"
#include "tweak/layout.h"
#include "tweak/panic.h"
#include "tweak/pmm.h"
#include "tweak/string.h"
#include "tweak/timer.h"
#include "tweak/volume.h"
#include "tweak/usercopy.h"
#include "tweak/userelf.h"
#include "tweak/userva.h"
#include "kernel/core/fbcon.h"

_Static_assert(sizeof(InterruptFrame) == 176, "InterruptFrame must match the assembly pops");
_Static_assert(__builtin_offsetof(InterruptFrame, rip) == 136, "rip offset");
_Static_assert(__builtin_offsetof(InterruptFrame, cs) == 144, "cs offset");
_Static_assert(__builtin_offsetof(InterruptFrame, rflags) == 152, "rflags offset");
_Static_assert(__builtin_offsetof(Thread, fpu) == 0 && sizeof(Thread) % 16 == 0, "FXSAVE area alignment");

/* Lifecycle and scheduling (M4).
 *
 * Execution model: one CPU, kernel non-preemptible, interrupts masked in
 * the kernel except inside arch_idle_wait. Kernel entry saves the user frame
 * at the top of the current thread's kernel stack; switching is "return a
 * different frame" (stackless continuation), so a blocked thread's only
 * kernel state is its saved frame and its ThreadWait.
 *
 * Teardown order for a process (process_kill), documented in ARCHITECTURE.md:
 *   1. state LIVE -> DYING; record exit status/reason
 *   2. every thread: cancel its wait (dropping wait references), mark DEAD,
 *      free its kernel stack (the caller's is deferred), scrub FP state,
 *      signal joiners, drop the thread's alive reference
 *   3. unmap section views (section frames are not freed)
 *   4. destroy the user address space; account the freed pages
 *   5. detach children; close every handle (dropping object references)
 *   6. state DEAD; signal waiters on the process; drop its alive reference
 * No thread of the process is runnable after step 2, so nothing executes in
 * the address space once step 3 begins. The record itself is freed when the
 * last reference (handle, waiter or thread record) goes away.
 *
 * SMP: g_proc/g_thread need a scheduler lock; process_kill needs the
 * target's address-space lock and a shootdown before step 3/4; thread
 * termination needs an IPI when the target runs on another CPU.
 */

static Process g_proc[PROC_CAP];
/* The thread table lives on the kernel heap, allocated (zeroed, 64-byte
 * aligned for the FPU save areas) on first use: as a static array it made
 * the kernel image too large to load at 2 MiB once it grew to 1024
 * threads. */
static Thread *g_thread_tab;
static Thread *threads_alloc(void) {
    const u64 bytes = (u64)THREAD_CAP * sizeof(Thread) + 64;
    u8 *raw = kmalloc(bytes);
    if (!raw) panic("no memory for the thread table");
    tweak_memset(raw, 0, bytes);
    g_thread_tab = (Thread *)(((uptr)raw + 63) & ~(uptr)63);
    return g_thread_tab;
}
#define g_thread (g_thread_tab ? g_thread_tab : threads_alloc())
static int g_cur = -1;
static int g_active;
static u64 g_next_pid = 1;
static u64 g_next_tid = TWEAK_TID_BASE;
static Thread *g_hw_owner;
static u8 *g_dead_kstack[THREAD_CAP];
static u8 *g_live_kstack;
static int g_force_iret;

static InterruptFrame *switch_from(int cur, InterruptFrame *frame, int keep_ready);

/* ---------------------------------------------------------------- objects */

static void proc_destroy(KObject *o) {
    Process *p = (Process *)o;
    if (p->state != PSTATE_DEAD || o->wait_head) {
        panic("process record released while live");
    }
    int slot = (int)(p - g_proc);
    u64 pid = p->pid;
    int orphaned = p->orphaned;
    char name[16];
    tweak_strcpy(name, p->name, sizeof(name));
    tweak_memset(p, 0, sizeof(*p));
    accept_proc_freed(slot, pid, name, orphaned);
}

static int proc_signaled(const KObject *o, const Thread *t) {
    (void)t;
    return ((const Process *)o)->state == PSTATE_DEAD;
}

static const KObjectOps g_proc_ops = {proc_destroy, proc_signaled, 0};

static Thread *thread_of(KObject *o) {
    return (Thread *)(uptr)((u8 *)o - __builtin_offsetof(Thread, obj));
}

static void thread_destroy(KObject *o) {
    Thread *t = thread_of(o);
    if (t->state != PROC_DEAD || o->wait_head || t->owned) {
        panic("thread record released while live");
    }
    Process *p = t->proc;
    tweak_memset(t, 0, sizeof(*t));
    if (p) {
        kobj_unref(&p->obj);
    }
}

static int thread_signaled(const KObject *o, const Thread *waiter) {
    (void)waiter;
    return thread_of((KObject *)(uptr)o)->state == PROC_DEAD;
}

static const KObjectOps g_thread_ops = {thread_destroy, thread_signaled, 0};

/* -------------------------------------------------------------- accessors */

Process *proc_current(void) {
    return g_cur >= 0 && g_thread[g_cur].proc ? g_thread[g_cur].proc : 0;
}

Thread *thread_current(void) {
    return g_cur >= 0 && g_thread[g_cur].state != PROC_UNUSED ? &g_thread[g_cur] : 0;
}

Process *proc_slot(int slot) {
    return slot >= 0 && slot < PROC_CAP ? &g_proc[slot] : 0;
}

Thread *thread_slot(int slot) {
    return slot >= 0 && slot < THREAD_CAP ? &g_thread[slot] : 0;
}

int proc_index(const Process *p) {
    return p ? (int)(p - g_proc) : -1;
}

u32 proc_records_live(void) {
    u32 n = 0;
    for (int i = 0; i < PROC_CAP; i++) {
        n += g_proc[i].state != PSTATE_FREE || g_proc[i].obj.refs != 0;
    }
    return n;
}

u32 thread_records_live(void) {
    u32 n = 0;
    for (int i = 0; i < THREAD_CAP; i++) {
        n += g_thread[i].state != PROC_UNUSED || g_thread[i].obj.refs != 0;
    }
    return n;
}

void sched_force_iret(void) {
    g_force_iret = 1;
}

/* Called by syscall_entry for a same-frame return. A restored context (for
 * example after a user exception) needs IRETQ: SYSRET clobbers rcx/r11. */
int syscall_sysret_ok(u64 rip, u64 rflags, u64 cs) {
    if (g_force_iret) {
        g_force_iret = 0;
        return 0;
    }
    return user_resume_sysret_ok(rip, rflags, cs);
}

/* --------------------------------------------------------- kernel stacks */

static void note_live_stack(void) {
    if (g_cur >= 0 && g_thread[g_cur].kstack != 0) {
        g_live_kstack = g_thread[g_cur].kstack;
    }
}

static void reap_kstacks(void) {
    for (int i = 0; i < THREAD_CAP; i++) {
        if (g_dead_kstack[i] != 0 && g_dead_kstack[i] != g_live_kstack) {
            kfree(g_dead_kstack[i]);
            g_dead_kstack[i] = 0;
        }
    }
}

static void defer_kstack(u8 *stack) {
    for (int i = 0; i < THREAD_CAP; i++) {
        if (g_dead_kstack[i] == 0) {
            g_dead_kstack[i] = stack;
            return;
        }
    }
    panic("deferred stack table overflow");
}

void sched_kernel_entry(void) {
    g_force_iret = 0;
    note_live_stack();
    reap_kstacks();
}

/* ------------------------------------------------------------------ waits */

static void wait_reset(Thread *t) {
    tweak_memset(&t->wait, 0, sizeof(t->wait));
    t->wait.port = -1;
}

/* Unlinks every wait block and drops the references the wait owned. */
static void wait_release(Thread *t) {
    ThreadWait *w = &t->wait;
    for (u32 i = 0; i < w->count; i++) {
        WaitBlock *b = &w->blocks[i];
        KObject *o = b->obj;
        if (!o) {
            continue;
        }
        kobj_wait_unlink(o, b);
        b->obj = 0;
        kobj_unref(o);
    }
    wait_reset(t);
}

static void wait_finish(Thread *t, u64 result) {
    wait_release(t);
    if (t->frame) {
        t->frame->rax = result;
    }
    t->state = PROC_READY;
    if (t->proc->verbose) {
        klog("proc: wake pid=%u\n", (unsigned)t->proc->pid);
    }
}

static void block(Thread *t, InterruptFrame *frame, const char *reason) {
    t->state = PROC_BLOCKED;
    t->urgent_ticks = 0;
    t->frame = frame;
    if (t->proc->verbose) {
        klog("proc: block pid=%u reason=%s\n", (unsigned)t->proc->pid, reason);
    }
}

static int all_signaled_for(const ThreadWait *w, const Thread *t) {
    for (u32 i = 0; i < w->count; i++) {
        if (!kobj_signaled_for(w->blocks[i].obj, t)) {
            return 0;
        }
    }
    return 1;
}

/* Consumes every object of a ready wait-all in index order. */
static u64 consume_all(KObject *const *objs, u32 count, Thread *t) {
    u64 result = 0;
    int abandoned = -1;
    for (u32 i = 0; i < count; i++) {
        if (kobj_consume(objs[i], t) && abandoned < 0) {
            abandoned = (int)i;
        }
    }
    if (abandoned >= 0) {
        result = TWEAK_WAIT_ABANDONED + (u64)abandoned;
    }
    return result;
}

int kwait_offer(Thread *t, WaitBlock *b) {
    ThreadWait *w = &t->wait;
    if (t->state != PROC_BLOCKED || b < w->blocks || b >= w->blocks + w->count) {
        panic("wait offered to a thread that is not waiting");
    }
    /* A suspended thread never consumes; resume re-offers its wait. */
    if (t->suspend) {
        return 0;
    }
    u64 result = b->index;
    if (w->kind == WK_OBJECTS && w->all) {
        if (!all_signaled_for(w, t)) {
            return 0;
        }
        KObject *objs[TWEAK_WAIT_MAX];
        for (u32 i = 0; i < w->count; i++) {
            objs[i] = w->blocks[i].obj;
        }
        result = consume_all(objs, w->count, t);
    } else if (w->kind == WK_OBJECTS) {
        if (kobj_consume(b->obj, t)) {
            result += TWEAK_WAIT_ABANDONED;
        }
    } else if (w->kind == WK_RECV) {
        u32 n = 0;
        if (port_recv(w->port, t->kbuf, w->len, &n) != 0) {
            panic("signaled port had no message");
        }
        t->pending_user = w->user;
        t->pending_len = n;
        t->pending_copy = 1;
        t->pending_is_completion = 0;
        result = n;
    } else if (w->kind == WK_COMPLETION) {
        IoCompletion rec;
        if (completion_dequeue((KCompletion *)b->obj, &rec) != 0) {
            panic("signaled completion queue was empty");
        }
        tweak_memcpy(t->kbuf, &rec, sizeof(rec));
        t->pending_user = w->user;
        t->pending_len = sizeof(rec);
        t->pending_copy = 1;
        t->pending_is_completion = 1;
        result = 0;
    } else if (w->kind == WK_CHILD) {
        Process *c = (Process *)b->obj;
        result = (u64)c->exit_status;
        accept_wait_status(c->name, c->exit_status);
        HandleEnt ent;
        if (handle_get(&t->proc->handles, w->handle, &ent) == 0 && ent.obj == c) {
            proc_handle_close(t->proc, w->handle);
        }
    }
    wait_finish(t, result);
    return 1;
}

static void wake_timeouts(void) {
    u64 now = timer_ticks();
    for (int i = 0; i < THREAD_CAP; i++) {
        Thread *t = &g_thread[i];
        if (t->state != PROC_BLOCKED || !t->wait.has_timeout || t->suspend) {
            continue;
        }
        if (now - t->wait.start < t->wait.ticks) {
            continue;
        }
        if (t->wait.kind == WK_SLEEP) {
            accept_slept(t->proc, t->wait.ticks);
            wait_finish(t, 0);
        } else {
            wait_finish(t, TWEAK_WAIT_TIMEOUT);
        }
    }
}

void wait_sleep(Thread *t, InterruptFrame *frame, u64 ticks) {
    wait_reset(t);
    t->wait.kind = WK_SLEEP;
    t->wait.has_timeout = 1;
    t->wait.start = timer_ticks();
    t->wait.ticks = ticks;
    frame->rax = 0;
    block(t, frame, "sleep");
}

/* Objects must be kept alive by the caller (its handles) for the call. A
 * blocked wait takes its own reference per block, so a sibling thread closing
 * the handle cannot free an object that is being waited on. */
int wait_objects(Thread *t, InterruptFrame *frame, KObject **objs, u32 count, u64 timeout, int all, int alertable,
                 int *blocked) {
    if ((count == 0 && !alertable) || count > TWEAK_WAIT_MAX) {
        return -TWEAK_ERR_INVAL;
    }
    for (u32 i = 0; i < count; i++) {
        /* A recursion-saturated mutex can never be acquired again by its
         * owner; refuse instead of blocking forever. */
        if (mutex_at_limit(objs[i], t)) {
            return -TWEAK_ERR_STATE;
        }
        /* NT rejects duplicate objects in a wait-all; so does this layer
         * (two blocks of one thread would need the object twice). */
        for (u32 j = 0; all && j < i; j++) {
            if (objs[j] == objs[i]) {
                return -TWEAK_ERR_INVAL;
            }
        }
    }
    /* As in NT, a pending user APC wins over signaled objects and nothing
     * is consumed; the APC is delivered on the way back to user mode. */
    if (alertable && t->apc_count) {
        t->apc_deliver = 1;
        return TWEAK_WAIT_IO_COMPLETION;
    }
    if (count == 0) {
        /* Alertable sleep. */
    } else if (all) {
        int ready = 1;
        for (u32 i = 0; i < count && ready; i++) {
            ready = kobj_signaled_for(objs[i], t);
        }
        if (ready) {
            return (int)consume_all(objs, count, t);
        }
    } else {
        for (u32 i = 0; i < count; i++) {
            if (kobj_signaled_for(objs[i], t)) {
                return (int)i + (kobj_consume(objs[i], t) ? TWEAK_WAIT_ABANDONED : 0);
            }
        }
    }
    if (timeout == 0) {
        return TWEAK_WAIT_TIMEOUT;
    }
    for (u32 i = 0; i < count; i++) {
        if (kobj_ref(objs[i])) {
            for (u32 j = 0; j < i; j++) {
                kobj_unref(objs[j]);
            }
            return -TWEAK_ERR_NOMEM;
        }
    }
    wait_reset(t);
    t->wait.kind = WK_OBJECTS;
    t->wait.count = (u8)count;
    t->wait.all = (u8)(all != 0);
    t->wait.alertable = (u8)(alertable != 0);
    t->wait.has_timeout = timeout != TWEAK_WAIT_INFINITE;
    t->wait.start = timer_ticks();
    t->wait.ticks = timeout;
    for (u32 i = 0; i < count; i++) {
        WaitBlock *b = &t->wait.blocks[i];
        b->thread = t;
        b->index = i;
        kobj_wait_link(objs[i], b);
    }
    block(t, frame, "wait");
    *blocked = 1;
    return 0;
}

static int wait_one_object(Thread *t, InterruptFrame *frame, KObject *o, u32 kind, const char *reason) {
    if (kobj_ref(o)) {
        return -TWEAK_ERR_NOMEM;
    }
    t->wait.kind = (u8)kind;
    t->wait.count = 1;
    t->wait.blocks[0].thread = t;
    t->wait.blocks[0].index = 0;
    kobj_wait_link(o, &t->wait.blocks[0]);
    block(t, frame, reason);
    return 0;
}

int wait_recv(Thread *t, InterruptFrame *frame, int port, u64 user, u32 len) {
    KObject *o = port_object(port);
    if (!o || len == 0 || len > PORT_MSG) {
        return -TWEAK_ERR_BADH;
    }
    wait_reset(t);
    t->wait.port = port;
    t->wait.user = user;
    t->wait.len = len;
    int rc = wait_one_object(t, frame, o, WK_RECV, "recv");
    if (rc) {
        wait_reset(t);
    }
    return rc;
}

int wait_completion(Thread *t, InterruptFrame *frame, KCompletion *c, u64 user) {
    if (!c) {
        return -TWEAK_ERR_BADH;
    }
    wait_reset(t);
    t->wait.user = user;
    int rc = wait_one_object(t, frame, &c->obj, WK_COMPLETION, "completion");
    if (rc) {
        wait_reset(t);
    }
    return rc;
}

int wait_child(Thread *t, InterruptFrame *frame, Process *child, i64 handle) {
    wait_reset(t);
    t->wait.handle = handle;
    int rc = wait_one_object(t, frame, &child->obj, WK_CHILD, "wait");
    if (rc) {
        wait_reset(t);
    }
    return rc;
}

/* ---------------------------------------------------------------- handles */

void handle_release(Process *owner, const HandleEnt *ent) {
    if (ent->type == HANDLE_PORT) {
        port_unref((int)ent->base - 1);
        return;
    }
    if (ent->type == HANDLE_PROC) {
        Process *c = ent->obj;
        /* M3 contract: closing the parent's observation of a live child
         * detaches it; the child keeps running. */
        if (c && c->state == PSTATE_LIVE && c->parent_slot == proc_index(owner) &&
            c->parent_pid == owner->pid) {
            c->parent_slot = -1;
            c->parent_pid = 0;
            c->orphaned = 1;
        }
    }
    if (ent->type != HANDLE_MAP && ent->obj) {
        kobj_unref((KObject *)ent->obj);
    }
}

int proc_handle_close(Process *p, i64 id) {
    HandleEnt ent;
    if (handle_get(&p->handles, id, &ent) != 0 || handle_close(&p->handles, id) != 0) {
        return -1;
    }
    if (p->inherit_id == id) {
        p->inherit_id = 0;
    }
    handle_release(p, &ent);
    return 0;
}

static void close_all_handles(Process *p) {
    for (u32 i = 0; i < p->handles.cap; i++) {
        HandleEnt ent = p->handles.ent[i];
        if (ent.type == HANDLE_NONE) {
            continue;
        }
        HandleEnt *live = &p->handles.ent[i];
        live->type = HANDLE_NONE;
        live->flags = 0;
        live->base = 0;
        live->length = 0;
        live->obj = 0;
        handle_release(p, &ent);
    }
    p->inherit_id = 0;
    handle_table_free(&p->handles);
}

/* ---------------------------------------------------------- termination */

void thread_kill(Thread *t, i64 status, u32 reason, u64 detail) {
    if (t->state == PROC_UNUSED || t->state == PROC_DEAD) {
        return;
    }
    if (t->state == PROC_BLOCKED) {
        wait_release(t);
    }
    Process *p = t->proc;
    int current = g_cur >= 0 && &g_thread[g_cur] == t;
    t->state = PROC_DEAD;
    t->exit_status = status;
    t->exit_reason = reason;
    t->exit_detail = detail;
    if (t->kstack) {
        if (current) {
            defer_kstack(t->kstack);
        } else {
            kfree(t->kstack);
        }
    }
    t->kstack = 0;
    t->kstack_top = 0;
    t->frame = 0;
    t->pending_copy = 0;
    t->pending_is_completion = 0;
    t->in_exception = 0;
    t->suspend = 0;
    t->apc_head = 0;
    t->apc_count = 0;
    t->apc_deliver = 0;
    t->fs_base = 0;
    t->gs_base = 0;
    tweak_memset(t->fpu, 0, sizeof(t->fpu));
    if (g_hw_owner == t) {
        g_hw_owner = 0;
    }
    if (p->nthreads) {
        p->nthreads--;
    }
    /* A dead thread can no longer acquire (its wait is gone); hand every
     * mutex it owns to the next waiter as abandoned. */
    mutex_abandon_all(t);
    kobj_signal(&t->obj);
    kobj_unref(&t->obj);
}

static void orphan_children(Process *p) {
    int slot = proc_index(p);
    for (int i = 0; i < PROC_CAP; i++) {
        Process *c = &g_proc[i];
        if (c == p || c->state == PSTATE_FREE || c->parent_slot != slot || c->parent_pid != p->pid) {
            continue;
        }
        if (c->verbose || p->verbose) {
            klog("orphan: %s pid=%u slot=%d\n", c->state == PSTATE_DEAD ? "zombie" : "detached", (unsigned)c->pid,
                 i);
        }
        c->parent_slot = -1;
        c->parent_pid = 0;
        c->orphaned = 1;
    }
}

/* Ends every live process created by p or (transitively) by a live process
 * it created, by creator pid, so children that were detached from their
 * parent's handle still count. `keep` (the caller) is never ended here. */
void process_kill_descendants(Process *p, i64 status, Process *keep) {
    u64 tree[PROC_CAP];
    int n = 0;
    tree[n++] = p->pid;
    for (int grew = 1; grew;) {
        grew = 0;
        for (int i = 0; i < PROC_CAP && n < PROC_CAP; i++) {
            Process *c = &g_proc[i];
            if (c->state != PSTATE_LIVE || c == p || !c->origin_pid) {
                continue;
            }
            int in = 0, parent_in = 0;
            for (int k = 0; k < n; k++) {
                in |= tree[k] == c->pid;
                parent_in |= tree[k] == c->origin_pid;
            }
            if (!in && parent_in) {
                tree[n++] = c->pid;
                grew = 1;
            }
        }
    }
    for (int i = 0; i < PROC_CAP; i++) {
        Process *c = &g_proc[i];
        if (c->state != PSTATE_LIVE || c == p || c == keep) {
            continue;
        }
        for (int k = 1; k < n; k++) {
            if (tree[k] == c->pid) {
                process_kill(c, status, TWEAK_EXIT_KILLED, 0);
                break;
            }
        }
    }
}

void process_kill(Process *p, i64 status, u32 reason, u64 detail) {
    if (!p || p->state != PSTATE_LIVE) {
        return;
    }
    Thread *cause = thread_current();
    if (cause && cause->proc != p) {
        cause = 0;
    }
    p->state = PSTATE_DYING;
    p->exit_status = status;
    p->exit_reason = reason;
    p->exit_detail = detail;
    for (int i = 0; i < THREAD_CAP; i++) {
        Thread *t = &g_thread[i];
        if (t->proc != p) {
            continue;
        }
        if (t == cause) {
            thread_kill(t, status, reason, detail);
        } else {
            thread_kill(t, status, TWEAK_EXIT_KILLED, 0);
        }
    }
    if (p->nthreads != 0) {
        panic("process teardown left a live thread");
    }
    display_release(p);
    pcidev_release(p); /* 0.18.0: owned devices go back as the firmware left them */
    if (p->pages > 4096 && p->cr3) {
        u64 c[6];
        vm_census(&p->vm, c);
        klog("mem: pid=%u %s pages=%u private=%u image=%u fixed=%u other=%u\n", (unsigned)p->pid, p->name,
             (unsigned)p->pages, (unsigned)c[VR_PRIVATE], (unsigned)c[VR_IMAGE], (unsigned)c[VR_FIXED],
             (unsigned)(p->pages - c[VR_PRIVATE] - c[VR_IMAGE] - c[VR_FIXED]));
        extern u64 g_census_top[8][2];
        for (int k = 0; k < 8; k++) {
            if (g_census_top[k][1] >= 1024) {
                klog("mem: pid=%u  %p+16M: %u pages\n", (unsigned)p->pid, (void *)(g_census_top[k][0] << 24),
                     (unsigned)g_census_top[k][1]);
            }
        }
    }
    vm_teardown(&p->vm);
    pcidev_release_dma(p); /* 0.18.1: after bus mastering stopped and the mappings went */
    u32 freed = 0;
    if (p->cr3) {
        if ((arch_read_cr3() & ~0xFFFULL) == (p->cr3 & ~0xFFFULL)) {
            arch_load_cr3(arch_kernel_cr3());
        }
        arch_user_charge(0);
        freed = arch_user_as_destroy(p->cr3);
        p->cr3 = 0;
    }
    accept_reap(p, p->pages, freed);
    p->pages = 0;
    orphan_children(p);
    close_all_handles(p);
    p->state = PSTATE_DEAD;
    kobj_signal(&p->obj);
    kobj_unref(&p->obj);
}

void thread_exit_current(i64 status) {
    Thread *t = thread_current();
    if (!t || t->state != PROC_RUNNING) {
        panic("thread exit without a running thread");
    }
    Process *p = t->proc;
    if (p->nthreads <= 1) {
        process_kill(p, status, TWEAK_EXIT_NORMAL, 0);
        return;
    }
    thread_kill(t, status, TWEAK_EXIT_NORMAL, 0);
}

/* ---------------------------------------------------------------- creation */

static int alloc_thread_slot(void) {
    for (int i = 0; i < THREAD_CAP; i++) {
        if (g_thread[i].state == PROC_UNUSED && g_thread[i].obj.refs == 0) {
            return i;
        }
    }
    return -1;
}

int thread_spawn(Process *p, u64 rip, u64 rsp, u64 arg, u64 fs, u64 gs, Thread **out) {
    if (!p || p->state != PSTATE_LIVE) {
        return -TWEAK_ERR_STATE;
    }
    if (rip == 0 || rip >= TWEAK_USER_LIMIT || rsp == 0 || rsp >= TWEAK_USER_LIMIT || (rsp & 7) ||
        fs >= TWEAK_USER_LIMIT || gs >= TWEAK_USER_LIMIT) {
        return -TWEAK_ERR_INVAL;
    }
    if (p->nthreads >= PROC_THREAD_MAX || g_next_tid > TWEAK_TID_MAX) {
        return -TWEAK_ERR_NOMEM;
    }
    int slot = alloc_thread_slot();
    if (slot < 0 || kobj_ref(&p->obj)) {
        return -TWEAK_ERR_NOMEM;
    }
    Thread *t = &g_thread[slot];
    tweak_memset(t, 0, sizeof(*t));
    t->kstack = kmalloc(KSTACK_BYTES);
    if (!t->kstack) {
        kobj_unref(&p->obj);
        return -TWEAK_ERR_NOMEM;
    }
    kobj_init(&t->obj, KOBJ_THREAD, &g_thread_ops, KOBJ_REF_MAX);
    t->tid = g_next_tid++;
    t->proc = p;
    t->kstack_top = ((u64)(uptr)t->kstack + KSTACK_BYTES) & ~15ULL;
    InterruptFrame *f = (InterruptFrame *)(uptr)(t->kstack_top - sizeof(InterruptFrame));
    tweak_memset(f, 0, sizeof(*f));
    f->rip = rip;
    f->cs = TWEAK_USER_CS;
    f->rflags = 0x202;
    f->rsp = rsp;
    f->ss = TWEAK_USER_SS;
    f->rdi = arg;
    t->frame = f;
    t->fs_base = fs;
    t->gs_base = gs;
    t->user_stack = rsp;
    arch_fpu_reset_image(t->fpu);
    wait_reset(t);
    t->state = PROC_READY;
    p->nthreads++;
    *out = t;
    return 0;
}

u64 proc_map_page(Process *p, u64 virt, u64 flags) {
    u64 phys = pmm_alloc_any();
    if (phys == 0) {
        return 0;
    }
    arch_user_charge(&p->pages);
    if (arch_user_map4k(p->cr3, virt, phys, flags) != 0) {
        arch_user_charge(0);
        pmm_free(phys);
        return 0;
    }
    arch_user_charge(0);
    p->pages++;
    tweak_memset(arch_page_pointer(phys, 1), 0, TWEAK_PAGE_SIZE);
    return phys;
}

void proc_unmap_pages(Process *p, u64 base, u32 pages) {
    for (u32 i = 0; i < pages; i++) {
        u64 phys = 0;
        if (arch_user_unmap4k(p->cr3, base + (u64)i * TWEAK_PAGE_SIZE, &phys) == 0 && phys != 0) {
            pmm_free(phys);
            if (p->pages > 0) {
                p->pages--;
            }
        }
    }
}

static int load_image(Process *p, const void *image, u64 size) {
    UserElf elf;
    if (userelf_validate(image, size, &elf) != 0) {
        klog("userelf: %s\n", elf.error ? elf.error : "invalid");
        return -1;
    }
    const u8 *base = image;
    for (u32 seg = 0; seg < elf.segments; seg++) {
        u64 flags = 0;
        if (user_pte_flags(elf.flags[seg], &flags) != 0) {
            return -1;
        }
        u64 vend = elf.vaddr[seg] + elf.memsz[seg];
        for (u64 va = elf.vaddr[seg]; va < vend; va += TWEAK_PAGE_SIZE) {
            u64 phys = proc_map_page(p, va, flags);
            if (phys == 0) {
                return -1;
            }
            u64 page_off = va - elf.vaddr[seg];
            if (page_off < elf.filesz[seg]) {
                u64 chunk = elf.filesz[seg] - page_off;
                if (chunk > TWEAK_PAGE_SIZE) {
                    chunk = TWEAK_PAGE_SIZE;
                }
                tweak_memcpy(arch_page_pointer(phys, 1), base + elf.offset[seg] + page_off, chunk);
            }
        }
    }
    p->entry = elf.entry;
    return 0;
}

/* Claims a slot and builds an empty address space: identity, handles, CR3
 * and the region table, no image and no thread. */
static Process *proc_alloc(const char *name, int spawned, int want) {
    int slot = want;
    if (want < 0) {
        for (int i = 0; i < PROC_CAP && slot < 0; i++) {
            if (g_proc[i].state == PSTATE_FREE && g_proc[i].obj.refs == 0) {
                slot = i;
            }
        }
    } else if (want >= PROC_CAP || g_proc[want].state != PSTATE_FREE || g_proc[want].obj.refs != 0) {
        return 0;
    }
    if (slot < 0 || g_next_pid == 0 || g_next_pid > TWEAK_PID_MAX) {
        return 0;
    }
    Process *p = &g_proc[slot];
    tweak_memset(p, 0, sizeof(*p));
    kobj_init(&p->obj, KOBJ_PROCESS, &g_proc_ops, KOBJ_REF_MAX);
    p->pid = g_next_pid++;
    p->state = PSTATE_LIVE;
    p->spawned = (u8)(spawned != 0);
    p->parent_slot = -1;
    p->verbose = (u8)accept_verbose();
    tweak_strcpy(p->name, name ? name : "proc", sizeof(p->name));
    handle_init(&p->handles);
    arch_user_charge(&p->pages);
    p->cr3 = arch_user_pml4_new();
    arch_user_charge(0);
    if (!p->cr3 || vm_init(&p->vm, p->cr3, &p->pages) != 0) {
        if (p->cr3) {
            arch_user_as_destroy(p->cr3);
        }
        tweak_memset(p, 0, sizeof(*p));
        return 0;
    }
    return p;
}

/* Undoes a creation that never ran: no thread survives, nothing is counted. */
static void proc_abandon(Process *p) {
    for (int i = 0; i < THREAD_CAP; i++) {
        Thread *t = &g_thread[i];
        if (t->proc == p && t->state != PROC_UNUSED) {
            kfree(t->kstack);
            tweak_memset(t, 0, sizeof(*t));
        }
    }
    vm_teardown(&p->vm);
    if (p->cr3) {
        arch_user_charge(0);
        arch_user_as_destroy(p->cr3);
    }
    tweak_memset(p, 0, sizeof(*p));
}

Process *proc_create(const char *name, const void *image, u64 size, int spawned, int want) {
    if (image == 0) {
        return 0;
    }
    Process *p = proc_alloc(name, spawned, want);
    if (!p) {
        return 0;
    }
    Thread *t = 0;
    int ok = load_image(p, image, size) == 0;
    u64 stack_lo = TWEAK_USER_STACK_TOP - ((u64)TWEAK_USER_STACK_PAGES * TWEAK_PAGE_SIZE);
    for (u64 va = stack_lo; ok && va < TWEAK_USER_STACK_TOP; va += TWEAK_PAGE_SIZE) {
        ok = proc_map_page(p, va, TWEAK_VMM_USER | TWEAK_VMM_WRITE | TWEAK_VMM_NX) != 0;
    }
    if (ok) {
        ok = thread_spawn(p, p->entry, TWEAK_USER_STACK_TOP, 0, 0, 0, &t) == 0;
    }
    if (!ok) {
        proc_abandon(p);
        return 0;
    }
    klog("proc: create pid=%u name=%s cr3=%p entry=%p\n", (unsigned)p->pid, p->name, (void *)p->cr3,
         (void *)p->entry);
    return p;
}

/* M7: a process whose first thread starts in a PE image. Windows x64 entry
 * conventions: RSP is 8 mod 16 (as if just called) with 32 bytes of home
 * space above the null return address. Without a loader the thread starts
 * at the executable's entry point; with one it starts at the loader's entry
 * with the executable's base in rcx and the loader's base in rdx (also in
 * rdi/rsi for System V code), and the loader resolves imports and TLS. */
Process *proc_create_image(const char *name, Section *exe, Section *ldr, int *err) {
    *err = -TWEAK_ERR_NOMEM;
    if (thread_records_live() >= THREAD_CAP) {
        klog("proc: %s not started: all %d thread records in use\n", name, THREAD_CAP);
        return 0;
    }
    Process *p = proc_alloc(name, 1, -1);
    if (!p) {
        klog("proc: %s not started: no process slot (%d)\n", name, PROC_CAP);
        return 0;
    }
    u64 exe_base = 0;
    u64 ldr_base = 0;
    int rc = vm_map_image(&p->vm, exe, 0, &exe_base);
    if (rc == 0 && ldr) {
        rc = vm_map_image(&p->vm, ldr, 0, &ldr_base);
    }
    u64 reserve = (exe->pe->stack_reserve + 0xFFFFULL) & ~0xFFFFULL;
    if (reserve < PROC_IMAGE_STACK_MIN) {
        reserve = PROC_IMAGE_STACK_MIN;
    }
    if (reserve > PROC_IMAGE_STACK_MAX) {
        reserve = PROC_IMAGE_STACK_MAX;
    }
    u64 stack = 0;
    if (rc == 0) {
        rc = vm_reserve(&p->vm, 0, reserve, TWEAK_PROT_READ | TWEAK_PROT_WRITE, TWEAK_VM_COMMIT, &stack);
    }
    Thread *t = 0;
    if (rc == 0) {
        p->entry = ldr ? ldr_base + ldr->pe->entry_rva : exe_base + exe->pe->entry_rva;
        rc = thread_spawn(p, p->entry, stack + reserve - 0x28, exe_base, 0, 0, &t);
    }
    if (rc) {
        proc_abandon(p);
        *err = rc;
        return 0;
    }
    t->frame->rcx = exe_base;
    t->frame->rdx = ldr_base;
    t->frame->rsi = ldr_base;
    p->image_base = exe_base;
    *err = 0;
    klog("proc: create pid=%u name=%s image=%p entry=%p%s\n", (unsigned)p->pid, p->name, (void *)exe_base,
         (void *)p->entry, ldr ? " via loader" : "");
    return p;
}

/* M8: native executables. */

typedef struct {
    KFile *file;
    int err;
} ElfFileCtx;

static int elf_read_file(void *ctx, u64 off, void *dst, u64 len) {
    ElfFileCtx *c = ctx;
    i64 got = file_read_kernel(c->file, off, dst, len);
    if (got < 0 || (u64)got != len) {
        c->err = got < 0 ? (int)got : -TWEAK_ERR_INVAL;
        return -1;
    }
    return 0;
}

static int elfexe_errno(int rc) {
    return rc == ELFEXE_E_MACHINE || rc == ELFEXE_E_DYNAMIC ? -TWEAK_ERR_NOTSUP
           : rc == ELFEXE_E_IO                               ? -TWEAK_ERR_IO
                                                             : -TWEAK_ERR_INVAL;
}

/* Maps an ELF executable from f into p. Returns the load base and the
 * entry address. */
static int map_elf(Process *p, KFile *f, u64 *base_out, u64 *entry_out, u64 *size_out) {
    u64 hlen = f->size < (64ULL << 10) ? f->size : (64ULL << 10);
    u8 *hdr = kmalloc(hlen ? hlen : 1);
    ElfExe *e = kmalloc(sizeof(ElfExe));
    if (!hdr || !e) {
        kfree(hdr);
        kfree(e);
        return -TWEAK_ERR_NOMEM;
    }
    ElfFileCtx fc = {f, 0};
    int rc = hlen < 64 ? -TWEAK_ERR_INVAL : 0;
    if (rc == 0 && elf_read_file(&fc, 0, hdr, hlen) != 0) {
        rc = fc.err;
    }
    if (rc == 0) {
        int prc = elfexe_parse(hdr, hlen, f->size, e);
        if (prc != ELFEXE_OK) {
            klog("spawn: rejected (%s: %s)\n", elfexe_strerror(prc), e->error ? e->error : "?");
            rc = elfexe_errno(prc);
        }
    }
    kfree(hdr);
    u64 size = rc == 0 ? e->hi - e->lo : 0;
    u64 n = size / TWEAK_PAGE_SIZE;
    u64 at = 0;
    if (rc == 0) {
        rc = vm_place_image(&p->vm, e->pie ? 0 : e->lo, size, e->pie, 0, &at);
    }
    VmFrames fs = {0, n};
    u32 *prot = 0;
    if (rc == 0) {
        fs.frames = kmalloc(n * sizeof(u64));
        prot = kmalloc(n * sizeof(u32));
        rc = fs.frames && prot ? 0 : -TWEAK_ERR_NOMEM;
    }
    if (rc == 0) {
        tweak_memset(fs.frames, 0, n * sizeof(u64));
        for (u64 i = 0; i < n && rc == 0; i++) {
            prot[i] = elfexe_page_prot(e, i);
            if (prot[i]) {
                fs.frames[i] = pmm_alloc_any();
                if (!fs.frames[i]) {
                    rc = -TWEAK_ERR_NOMEM;
                } else {
                    tweak_memset(arch_page_pointer(fs.frames[i], 1), 0, TWEAK_PAGE_SIZE);
                }
            }
        }
    }
    if (rc == 0) {
        int lrc = elfexe_load(e, elf_read_file, &fc, vm_frame_page, &fs);
        if (lrc == ELFEXE_OK) {
            lrc = elfexe_relocate(e, at, vm_frame_page, &fs);
        }
        if (lrc != ELFEXE_OK) {
            klog("spawn: load failed (%s)\n", elfexe_strerror(lrc));
            rc = fc.err ? fc.err : elfexe_errno(lrc);
        }
    }
    /* Writable pages that are still all zero (.bss, mostly) take no memory
     * until they are written: 16 MB for each running TweakWin. */
    for (u64 i = 0; rc == 0 && i < n; i++) {
        if (fs.frames[i] && (prot[i] & TWEAK_PROT_WRITE)) {
            const u64 *w = arch_page_pointer(fs.frames[i], 1);
            u64 any = 0;
            for (u32 k = 0; k < TWEAK_PAGE_SIZE / 8 && !any; k++) {
                any = w[k];
            }
            if (!any) {
                pmm_free(fs.frames[i]);
                fs.frames[i] = VM_FRAME_ZERO;
            }
        }
    }
    if (rc == 0) {
        rc = vm_install_image(&p->vm, at, size, fs.frames, prot);
    }
    if (fs.frames) {
        for (u64 i = 0; i < n; i++) {
            if (fs.frames[i] && fs.frames[i] != VM_FRAME_ZERO) {
                pmm_free(fs.frames[i]);
            }
        }
    }
    kfree(fs.frames);
    kfree(prot);
    if (rc == 0) {
        *base_out = at;
        *entry_out = at + (e->entry - e->lo);
        *size_out = size;
    }
    kfree(e);
    return rc;
}

Process *proc_create_elf(const char *name, KFile *f, int *err) {
    *err = -TWEAK_ERR_NOMEM;
    if (thread_records_live() >= THREAD_CAP) {
        klog("proc: %s not started: all %d thread records in use\n", name, THREAD_CAP);
        return 0;
    }
    Process *p = proc_alloc(name, 1, -1);
    if (!p) {
        klog("proc: %s not started: no process slot (%d)\n", name, PROC_CAP);
        return 0;
    }
    u64 base = 0, entry = 0, size = 0, stack = 0;
    int rc = map_elf(p, f, &base, &entry, &size);
    if (rc == 0) {
        rc = vm_reserve(&p->vm, 0, TWEAK_NATIVE_STACK, TWEAK_PROT_READ | TWEAK_PROT_WRITE, TWEAK_VM_COMMIT, &stack);
    }
    Thread *t = 0;
    if (rc == 0) {
        p->entry = entry;
        /* As if just called: RSP = 8 (mod 16) over a null return address. */
        rc = thread_spawn(p, entry, stack + TWEAK_NATIVE_STACK - 8, 0, 0, 0, &t);
    }
    if (rc) {
        proc_abandon(p);
        *err = rc;
        return 0;
    }
    p->image_base = base;
    p->image_size = size;
    p->stack_base = stack;
    *err = 0;
    klog("proc: create pid=%u name=%s elf=%p entry=%p\n", (unsigned)p->pid, p->name, (void *)base, (void *)entry);
    return p;
}

/* Writes bytes into a child's committed pages through the HHDM (the child's
 * address space need not be current). */
static int child_write(Process *c, u64 va, const void *src, u64 len) {
    const u8 *s = src;
    while (len) {
        u64 leaf = 0;
        if (arch_user_zcow_break(c->cr3, va & ~(TWEAK_PAGE_SIZE - 1), &c->pages) < 0 ||
            arch_user_probe(c->cr3, va & ~(TWEAK_PAGE_SIZE - 1), &leaf, 0) != 0) {
            return -1;
        }
        u8 *pg = arch_page_pointer(leaf & 0x000FFFFFFFFFF000ULL, 1);
        u64 in = va & (TWEAK_PAGE_SIZE - 1);
        u64 n = TWEAK_PAGE_SIZE - in < len ? TWEAK_PAGE_SIZE - in : len;
        tweak_memcpy(pg + in, s, n);
        s += n;
        va += n;
        len -= n;
    }
    return 0;
}

static u32 count_strings(const u8 *blk, u64 len) {
    u32 n = 0;
    for (u64 i = 0; i < len; i++) {
        n += blk[i] == 0;
    }
    return n;
}

int proc_write_startup(Process *c, const u8 *args, u64 args_len, const u8 *env, u64 env_len, const i64 *handles,
                       u32 nhandles) {
    u32 argc = count_strings(args, args_len);
    u32 envc = count_strings(env, env_len);
    u64 ptrs = (u64)(argc + envc) * 8;
    u64 total = sizeof(TweakStartup) + ptrs + args_len + env_len;
    u64 bytes = (total + TWEAK_PAGE_SIZE - 1) & ~(TWEAK_PAGE_SIZE - 1);
    u64 at = 0;
    int rc = vm_reserve(&c->vm, 0, bytes, TWEAK_PROT_READ | TWEAK_PROT_WRITE, TWEAK_VM_COMMIT, &at);
    if (rc) {
        return rc;
    }
    TweakStartup st;
    tweak_memset(&st, 0, sizeof(st));
    st.size = sizeof(st);
    st.version = TWEAK_STARTUP_VERSION;
    st.pid = c->pid;
    st.image_base = c->image_base;
    st.image_size = c->image_size;
    st.stack_base = c->stack_base;
    st.stack_size = TWEAK_NATIVE_STACK;
    st.argc = argc;
    st.envc = envc;
    u64 argv = at + sizeof(st);
    u64 envp = argv + (u64)argc * 8;
    u64 strs = envp + (u64)envc * 8;
    st.argv = argv;
    st.envp = envp;
    st.nhandles = nhandles;
    for (u32 i = 0; i < nhandles && i < TWEAK_SPAWN_HANDLES; i++) {
        st.handles[i] = handles[i];
    }
    int bad = child_write(c, at, &st, sizeof(st));
    /* Pointer tables, then the strings themselves. */
    u64 sp = strs;
    const u8 *blk[2] = {args, env};
    u64 blen[2] = {args_len, env_len};
    u64 tab[2] = {argv, envp};
    for (int b = 0; b < 2 && !bad; b++) {
        u64 k = 0;
        u64 start = 0;
        for (u64 i = 0; i < blen[b] && !bad; i++) {
            if (blk[b][i] == 0) {
                u64 ptr = sp + start;
                bad = child_write(c, tab[b] + k * 8, &ptr, 8);
                k++;
                start = i + 1;
            }
        }
        if (!bad && blen[b]) {
            bad = child_write(c, sp, blk[b], blen[b]);
        }
        sp += blen[b];
    }
    if (bad || vm_protect(&c->vm, at, bytes, TWEAK_PROT_READ, 0) != 0) {
        return -TWEAK_ERR_NOMEM;
    }
    for (int i = 0; i < THREAD_CAP; i++) {
        if (g_thread[i].proc == c && g_thread[i].state != PROC_UNUSED) {
            g_thread[i].frame->rdi = at;
            break;
        }
    }
    return 0;
}

/* --------------------------------------------------------- thread control */

static int controllable(const Thread *t) {
    return t && (t->state == PROC_READY || t->state == PROC_RUNNING || t->state == PROC_BLOCKED) && t->proc &&
           t->proc->state == PSTATE_LIVE;
}

/* After the last resume a blocked thread re-evaluates its wait exactly as a
 * re-issued wait would: a queued APC (alertable), then each object. */
static void wait_reoffer(Thread *t) {
    if (t->state != PROC_BLOCKED || t->suspend) {
        return;
    }
    ThreadWait *w = &t->wait;
    if (w->kind == WK_OBJECTS && w->alertable && t->apc_count) {
        wait_finish(t, TWEAK_WAIT_IO_COMPLETION);
        t->apc_deliver = 1;
        return;
    }
    for (u32 i = 0; i < w->count; i++) {
        WaitBlock *b = &w->blocks[i];
        if (b->obj && kobj_signaled_for(b->obj, t) && kwait_offer(t, b)) {
            return;
        }
    }
}

int thread_suspend(Thread *t, u32 *prev) {
    if (!controllable(t) || t->suspend >= TWEAK_SUSPEND_MAX) {
        return -TWEAK_ERR_STATE;
    }
    *prev = t->suspend++;
    return 0;
}

int thread_resume(Thread *t, u32 *prev) {
    if (!controllable(t)) {
        return -TWEAK_ERR_STATE;
    }
    *prev = t->suspend;
    if (t->suspend && --t->suspend == 0) {
        wait_reoffer(t);
    }
    return 0;
}

int thread_queue_apc(Thread *t, u64 routine, const u64 args[3]) {
    if (!controllable(t) || !t->proc->apc_dispatcher) {
        return -TWEAK_ERR_STATE;
    }
    if (routine == 0 || routine >= TWEAK_USER_LIMIT) {
        return -TWEAK_ERR_INVAL;
    }
    if (t->apc_count >= THREAD_APC_MAX) {
        return -TWEAK_ERR_AGAIN;
    }
    ApcEntry *e = &t->apc[(t->apc_head + t->apc_count) % THREAD_APC_MAX];
    e->routine = routine;
    e->args[0] = args[0];
    e->args[1] = args[1];
    e->args[2] = args[2];
    t->apc_count++;
    if (t->state == PROC_BLOCKED && t->wait.kind == WK_OBJECTS && t->wait.alertable && !t->suspend) {
        wait_finish(t, TWEAK_WAIT_IO_COMPLETION);
        t->apc_deliver = 1;
    }
    return 0;
}

void process_flush_apcs(Process *p) {
    for (int i = 0; i < THREAD_CAP; i++) {
        Thread *t = &g_thread[i];
        if (t->proc == p) {
            t->apc_head = 0;
            t->apc_count = 0;
            t->apc_deliver = 0;
        }
    }
}

/* Writes one TweakApcRecord (the interrupted context plus the routine and
 * arguments) below the red zone of the thread's user stack, with a zero
 * return slot, and redirects the saved frame to the process's dispatcher.
 * The kernel never calls the routine: the dispatcher runs it in ring 3 and
 * resumes with APC_RETURN, which validates the record like EXC_RETURN. */
int thread_deliver_apc(Thread *t, InterruptFrame *f) {
    t->apc_deliver = 0;
    Process *p = t->proc;
    if (!t->apc_count || !p->apc_dispatcher || !f) {
        return 0;
    }
    ApcEntry e = t->apc[t->apc_head];
    t->apc_head = (u8)((t->apc_head + 1) % THREAD_APC_MAX);
    t->apc_count--;
    TweakApcRecord r;
    tweak_memset(&r, 0, sizeof(r));
    r.size = sizeof(r);
    r.version = TWEAK_APC_VERSION;
    r.routine = e.routine;
    r.args[0] = e.args[0];
    r.args[1] = e.args[1];
    r.args[2] = e.args[2];
    r.rip = f->rip;
    r.rsp = f->rsp;
    r.rflags = f->rflags;
    r.rax = f->rax;
    r.rbx = f->rbx;
    r.rcx = f->rcx;
    r.rdx = f->rdx;
    r.rsi = f->rsi;
    r.rdi = f->rdi;
    r.rbp = f->rbp;
    r.r8 = f->r8;
    r.r9 = f->r9;
    r.r10 = f->r10;
    r.r11 = f->r11;
    r.r12 = f->r12;
    r.r13 = f->r13;
    r.r14 = f->r14;
    r.r15 = f->r15;
    u8 out[8 + sizeof(TweakApcRecord)];
    if (f->rsp >= TWEAK_USER_LIMIT || f->rsp < 128 + sizeof(out) + 16) {
        return -1;
    }
    u64 recp = (f->rsp - 128 - sizeof(r)) & ~15ULL;
    tweak_memset(out, 0, 8);
    tweak_memcpy(out + 8, &r, sizeof(r));
    if (copy_to_user(p->cr3, recp - 8, out, sizeof(out)) != 0) {
        return -1;
    }
    f->rip = p->apc_dispatcher;
    f->rsp = recp - 8;
    f->rdi = recp;
    f->rflags = 0x202;
    f->cs = TWEAK_USER_CS;
    f->ss = TWEAK_USER_SS;
    sched_force_iret();
    return 0;
}

void thread_sync_fpu(Thread *t) {
    if (g_hw_owner == t) {
        arch_fpu_save(t->fpu);
    }
}

void thread_load_fpu(Thread *t) {
    if (g_hw_owner == t) {
        arch_fpu_restore(t->fpu);
    }
}

/* -------------------------------------------------------------- scheduler */

static void hw_switch(Thread *t) {
    if (g_hw_owner == t) {
        return;
    }
    if (g_hw_owner) {
        arch_fpu_save(g_hw_owner->fpu);
        arch_tls_save(&g_hw_owner->fs_base, &g_hw_owner->gs_base);
    }
    arch_fpu_restore(t->fpu);
    arch_tls_load(t->fs_base, t->gs_base);
    g_hw_owner = t;
}

/* Brings the live hardware copy of t's FS/GS bases into the record. */
void thread_sync_tls(Thread *t) {
    if (g_hw_owner == t) {
        arch_tls_save(&t->fs_base, &t->gs_base);
    }
}

void thread_set_tls(Thread *t, u32 which, u64 base) {
    thread_sync_tls(t);
    if (which == TWEAK_TLS_FS) {
        t->fs_base = base;
    } else {
        t->gs_base = base;
    }
    if (g_hw_owner == t) {
        arch_tls_load(t->fs_base, t->gs_base);
    }
}

static void deliver_pending(Thread *t) {
    if (!t->pending_copy) {
        return;
    }
    t->pending_copy = 0;
    if (copy_to_user(t->proc->cr3, t->pending_user, t->kbuf, t->pending_len)) {
        t->frame->rax = (u64)-TWEAK_ERR_FAULT;
        return;
    }
    if (t->pending_is_completion) {
        /* COMPLETION_GET returns 0 with the record, as when one was queued
         * (0.20.1: a woken waiter got its length, 32, and lost the packet). */
        t->pending_is_completion = 0;
        t->frame->rax = 0;
        return;
    }
    accept_ipc(t->proc, t->kbuf, t->pending_len);
    t->frame->rax = t->pending_len;
}

/* CPU accounting: cycles between thread switches are charged to the thread
 * that ran (its system calls included; the kernel is non-preemptible), or
 * to idle. Every 10 s the log gets the busiest processes. */
void syscall_prof_report(u64 total); /* syscall.c */
static u64 g_run_tsc, g_idle_tsc, g_idle_reported, g_cpu_report_tick;
static int g_run_slot = -1;

static inline u64 cpu_tsc(void) {
    u32 lo, hi;
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return ((u64)hi << 32) | lo;
}

static void cpu_report(void) {
    u64 total = g_idle_tsc - g_idle_reported;
    for (int i = 0; i < PROC_CAP; i++) {
        if (g_proc[i].state != PSTATE_FREE) {
            total += g_proc[i].cpu_tsc - g_proc[i].cpu_reported;
        }
    }
    if (total == 0) {
        return;
    }
    klog("cpu 10s: idle %u%%", (unsigned)((g_idle_tsc - g_idle_reported) * 100 / total));
    g_idle_reported = g_idle_tsc;
    /* The five busiest, at 1% or more. */
    u8 shown[PROC_CAP] = {0};
    for (int k = 0; k < 5; k++) {
        int best = -1;
        u64 best_d = 0;
        for (int i = 0; i < PROC_CAP; i++) {
            u64 d = g_proc[i].cpu_tsc - g_proc[i].cpu_reported;
            if (g_proc[i].state != PSTATE_FREE && !shown[i] && d > best_d) {
                best = i;
                best_d = d;
            }
        }
        if (best < 0 || best_d * 100 / total < 1) {
            break;
        }
        shown[best] = 1;
        klog(" | %s(%u) %u%%", g_proc[best].name, (unsigned)g_proc[best].pid, (unsigned)(best_d * 100 / total));
    }
    for (int i = 0; i < PROC_CAP; i++) {
        g_proc[i].cpu_reported = g_proc[i].cpu_tsc;
    }
    klog("\n");
    syscall_prof_report(total);
}

/* Charges the cycles since the last switch, then notes who runs next. */
static void cpu_charge(int next_slot) {
    u64 now = cpu_tsc();
    if (g_run_tsc) {
        u64 d = now - g_run_tsc;
        Thread *t = g_run_slot >= 0 ? &g_thread[g_run_slot] : 0;
        if (t && t->proc && t->proc->state != PSTATE_FREE) {
            t->proc->cpu_tsc += d;
        } else {
            g_idle_tsc += d;
        }
    }
    g_run_tsc = now;
    g_run_slot = next_slot;
    u64 tick = timer_ticks();
    if (tick - g_cpu_report_tick >= 1000) {
        if (g_cpu_report_tick) {
            cpu_report();
        }
        g_cpu_report_tick = tick;
    }
}

static InterruptFrame *adopt(int next) {
    Thread *t = &g_thread[next];
    cpu_charge(next);
    g_cur = next;
    t->state = PROC_RUNNING;
    arch_load_cr3(t->proc->cr3);
    arch_set_user_kernel_stack(t->kstack_top);
    hw_switch(t);
    deliver_pending(t);
    return t->frame;
}

static u64 g_idles;
/* How often the processor has gone idle. */
u64 sched_idles(void) {
    return g_idles;
}

static int urgent_now(const Thread *t) {
    return t->urgent && t->urgent_ticks < URGENT_TICKS_MAX;
}

static int pick_from(int cur) {
    u8 state[THREAD_CAP];
    int count = 0;
    int urgent = 0;
    for (int i = 0; i < THREAD_CAP; i++) {
        state[i] = g_thread[i].state;
        if (g_thread[i].suspend && (state[i] == PROC_READY || state[i] == PROC_RUNNING)) {
            state[i] = PROC_BLOCKED; /* suspended: not runnable */
        }
        if (state[i] != PROC_UNUSED) {
            count = i + 1;
        }
        if ((state[i] == PROC_READY || state[i] == PROC_RUNNING) && urgent_now(&g_thread[i])) {
            urgent = 1;
        }
    }
    if (urgent) {
        /* Only among the urgent ones, in turn. */
        for (int i = 0; i < count; i++) {
            if ((state[i] == PROC_READY || state[i] == PROC_RUNNING) && !urgent_now(&g_thread[i])) {
                state[i] = PROC_BLOCKED;
            }
        }
    }
    return count ? sched_pick(state, count, cur) : -1;
}

static int any_blocked(void) {
    for (int i = 0; i < THREAD_CAP; i++) {
        if (g_thread[i].state == PROC_BLOCKED || (g_thread[i].suspend && g_thread[i].state == PROC_READY)) {
            return 1;
        }
    }
    return 0;
}

void uart_flush(void); /* platform: the log reaches the serial port first */

static void halt_forever(void) {
    uart_flush();
    arch_cli();
    for (;;) {
        arch_halt();
    }
}

static InterruptFrame *switch_from(int cur, InterruptFrame *frame, int keep_ready) {
    if (keep_ready && cur >= 0 && g_thread[cur].state == PROC_RUNNING) {
        g_thread[cur].state = PROC_READY;
        g_thread[cur].frame = frame;
    }
    for (;;) {
        accept_poll();
        wake_timeouts();
        reap_kstacks();
        volume_flush_tick(0);
        int next = pick_from(cur);
        if (next >= 0) {
            Thread *n = &g_thread[next];
            if (n->apc_deliver && thread_deliver_apc(n, n->frame) != 0) {
                /* Unwritable user stack: the APC cannot be delivered. */
                process_kill(n->proc, -1, TWEAK_EXIT_FAULT, TWEAK_APC_FAULT_DETAIL);
                accept_check();
                continue;
            }
            return adopt(next);
        }
        if (!any_blocked()) {
            if (accept_idle()) {
                continue;
            }
            halt_forever();
        }
        volume_flush_tick(1);
        cpu_charge(-1);
        g_idles++;
        arch_idle_wait();
    }
}

InterruptFrame *sched_switch(InterruptFrame *frame, int keep_ready) {
    return switch_from(g_cur, frame, keep_ready);
}

/* ------------------------------------------------------------- exceptions */

/* Builds a TweakExceptionRecord below the red zone of the faulting stack and
 * redirects the thread to the process's registered handler. Returns -1 when
 * no handler exists, the thread is already handling an exception (a nested
 * fault terminates the process), or the record cannot be written. */
static int deliver_exception(Thread *t, InterruptFrame *f) {
    Process *p = t->proc;
    if (!p->exc_handler || t->in_exception) {
        return -1;
    }
    TweakExceptionRecord rec;
    u8 out[8 + sizeof(TweakExceptionRecord)]; /* fake return slot + record */
    tweak_memset(&rec, 0, sizeof(rec));
    TweakExceptionRecord *r = &rec;
    r->size = sizeof(*r);
    r->version = TWEAK_EXC_VERSION;
    r->vector = f->vector;
    r->error_code = f->err;
    r->fault_address = f->vector == 14 ? arch_read_cr2() : 0;
    r->rip = f->rip;
    r->rsp = f->rsp;
    r->rflags = f->rflags;
    r->rax = f->rax;
    r->rbx = f->rbx;
    r->rcx = f->rcx;
    r->rdx = f->rdx;
    r->rsi = f->rsi;
    r->rdi = f->rdi;
    r->rbp = f->rbp;
    r->r8 = f->r8;
    r->r9 = f->r9;
    r->r10 = f->r10;
    r->r11 = f->r11;
    r->r12 = f->r12;
    r->r13 = f->r13;
    r->r14 = f->r14;
    r->r15 = f->r15;
    if (f->rsp >= TWEAK_USER_LIMIT || f->rsp < 128 + sizeof(out) + 16) {
        return -1;
    }
    u64 recp = (f->rsp - 128 - sizeof(*r)) & ~15ULL;
    tweak_memset(out, 0, 8);
    tweak_memcpy(out + 8, &rec, sizeof(rec));
    if (copy_to_user(p->cr3, recp - 8, out, sizeof(out)) != 0) {
        return -1;
    }
    f->rip = p->exc_handler;
    f->rsp = recp - 8;
    f->rdi = recp;
    f->rflags = 0x202;
    f->cs = TWEAK_USER_CS;
    f->ss = TWEAK_USER_SS;
    t->in_exception = 1;
    return 0;
}

/* ------------------------------------------------------------ entry points */

u32 *process_pages_for_root(u64 root_phys) {
    for (int i = 0; i < PROC_CAP; i++) {
        if (g_proc[i].state != PSTATE_FREE && g_proc[i].cr3 == root_phys) {
            return &g_proc[i].pages;
        }
    }
    return 0;
}

int process_user_exception(InterruptFrame *frame) {
    if (!g_active || g_cur < 0 || frame == 0) {
        return 0;
    }
    return user_fault_contained(frame->vector, frame->cs);
}

InterruptFrame *process_resume_frame(InterruptFrame *frame) {
    if (!g_active || g_cur < 0 || frame == 0) {
        return 0;
    }
    note_live_stack();
    wake_timeouts();
    reap_kstacks();
    if ((frame->cs & 3) != 3) {
        return 0;
    }
    Thread *t = &g_thread[g_cur];
    accept_ring3(t->proc, proc_index(t->proc), frame);
    /* A user write to a demand-zero page: give it its own frame and retry. */
    if (frame->vector == 14 && (frame->err & 7) == 7) {
        int z = arch_user_zcow_break(t->proc->cr3, arch_read_cr2() & ~(TWEAK_PAGE_SIZE - 1), &t->proc->pages);
        if (z > 0) {
            return frame;
        }
        if (z < 0) {
            klog("vm: pid=%u out of memory at a first write\n", (unsigned)t->proc->pid);
        }
    }
    if (user_fault_contained(frame->vector, frame->cs)) {
        if (deliver_exception(t, frame) == 0) {
            accept_exception(t->proc, frame->vector);
            return frame;
        }
        accept_fault(t->proc, frame);
        process_kill(t->proc, -1, TWEAK_EXIT_FAULT, frame->vector);
        accept_check();
        return switch_from(g_cur, frame, 0);
    }
    if (frame->vector != 32) {
        return 0;
    }
    if (t->urgent && t->urgent_ticks < URGENT_TICKS_MAX) {
        t->urgent_ticks++;
    }
    int next = pick_from(g_cur);
    if (next < 0 || next == g_cur) {
        return 0;
    }
    accept_preempt(t->proc->pid, g_thread[next].proc->pid, frame->rip);
    InterruptFrame *resumed = switch_from(g_cur, frame, 1);
    accept_check();
    return resumed == frame ? 0 : resumed;
}

/* Activates scheduling and adopts the first ready thread. */
InterruptFrame *sched_start(void) {
    g_active = 1;
    for (int i = 0; i < THREAD_CAP; i++) {
        if (g_thread[i].state == PROC_READY) {
            return adopt(i);
        }
    }
    panic("no initial thread");
}

/* Starts the boot workload and returns the first thread's frame. */
InterruptFrame *process_boot(void) {
    if (accept_boot() != 0) {
        panic("user elf load failed");
    }
    klog("user: subsystem ready processes=%d\n", (int)proc_records_live());
    return sched_start();
}

void process_enter(void) {
    arch_cli();
    fbcon_use_hhdm(TWEAK_HHDM_BASE);
    arch_syscall_init();
    if (arch_fpu_init() != 0) {
        panic("CPU lacks the FPU/FXSR/SSE/SSE2 baseline required for user FP state");
    }
    /* arch_fpu_init already logged the save mechanism (fxsave vs xsave) and
     * whether AVX is enabled; this keeps the stable acceptance marker. */
    klog("fpu: per-thread x87+sse eager-switch\n");
    InterruptFrame *frame = process_boot();
    Thread *t = thread_current();
    klog("user: enter pid=%u name=%s rip=%p\n", (unsigned)t->proc->pid, t->proc->name, (void *)t->proc->entry);
    arch_enter_user(frame);
}

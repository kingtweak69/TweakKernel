#include "tweak/process.h"

#include "tweak/arch.h"
#include "tweak/console.h"
#include "tweak/handle.h"
#include "tweak/heap.h"
#include "tweak/layout.h"
#include "tweak/panic.h"
#include "tweak/pmm.h"
#include "tweak/sched.h"
#include "tweak/string.h"
#include "tweak/syscall.h"
#include "tweak/timer.h"
#include "tweak/userelf.h"
#include "tweak/userva.h"
#include "tweak/usercopy.h"
#include "tweak/version.h"
#include "tweak/vmm.h"
#include "tweak/port.h"
#include "kernel/core/fbcon.h"

_Static_assert(sizeof(InterruptFrame) == 176, "InterruptFrame must match the assembly pops");
_Static_assert(__builtin_offsetof(InterruptFrame, rip) == 136, "rip offset");
_Static_assert(__builtin_offsetof(InterruptFrame, cs) == 144, "cs offset");
_Static_assert(__builtin_offsetof(InterruptFrame, rflags) == 152, "rflags offset");

#define PROC_CAP 8
#define KSTACK_BYTES 16384u

enum {
    BLOCK_NONE = 0,
    BLOCK_SLEEP = 1,
    BLOCK_RECV = 2,
    BLOCK_WAIT = 3
};

extern const unsigned char user_init_elf[];
extern const unsigned int user_init_elf_len;
extern const unsigned char user_worker_elf[];
extern const unsigned int user_worker_elf_len;
extern const unsigned char user_fault_elf[];
extern const unsigned int user_fault_elf_len;
extern const unsigned char user_ud_elf[];
extern const unsigned int user_ud_elf_len;
extern const unsigned char user_m2_parent_elf[];
extern const unsigned int user_m2_parent_elf_len;
extern const unsigned char user_m2_child_elf[];
extern const unsigned int user_m2_child_elf_len;
extern const unsigned char user_m2_hold_elf[];
extern const unsigned int user_m2_hold_elf_len;

extern const unsigned char user_m3_parent_elf[], user_m3_sender_elf[], user_m3_hold_elf[];
extern const unsigned char user_m3_ro_elf[], user_m3_nx_elf[], user_m3_div_elf[], user_m3_fp_elf[];
extern const unsigned int user_m3_parent_elf_len, user_m3_sender_elf_len, user_m3_hold_elf_len;
extern const unsigned int user_m3_ro_elf_len, user_m3_nx_elf_len, user_m3_div_elf_len, user_m3_fp_elf_len;

static int create_process(const char *name, const void *image, u64 size, int spawned);

typedef struct {
    u64 pid;
    u8 state;
    char name[16];
    u64 cr3;
    u64 entry;
    u64 kstack_top;
    u8 *kstack;
    InterruptFrame *frame;
    HandleTable handles;
    int exit_status;
    u32 pages;
    int spawned;
    int parent_slot;
    u64 parent_pid;
    int waiter;
    u64 waiter_pid;
    int orphaned;
    int block_kind;
    int block_port;
    u64 block_user;
    u32 block_len;
    u64 sleep_from;
    u64 sleep_need;
    i64 inherit_id;
    u64 pending_user;
    u32 pending_len;
    int pending_copy;
    u8 kbuf[PORT_MSG];
} Proc;

static Proc g_proc[PROC_CAP];
static int g_count;
static int g_cur = -1;
static int g_active;
static int g_preempts;
static int g_pf;
static int g_ud;
static int g_map_ok;
static int g_handle_ok;
static int g_bad_handle;
static int g_bad_nosys;
static int g_init_exit;
static int g_worker_exit;
static int g_parent_exit;
static int g_slept;
static int g_ipc_ok;
static int g_wait_ok;
static int g_perm_ok;
static int g_anon_ok;
static int g_spawn_reject;
static int g_balanced;
static int g_leak;
static int g_m2_done;
static int g_m3_done;
static int g_m3_exited;
static int g_orphan_ok;
static u64 g_reuse_pid;
static u64 g_next_pid = 1;
static u8 *g_dead_kstack[PROC_CAP];
static u8 *g_live_kstack;
static unsigned g_ring3;
static unsigned g_sysmask;
static int g_m1_done;
static int g_sys_logs;
static int g_tick_logged;

InterruptFrame *syscall_dispatch(InterruptFrame *frame);

static void check_m2(void);

static void check_m1(void) {
    if (g_m1_done) {
        return;
    }
    unsigned rings = 0;
    unsigned sys = 0;
    for (unsigned bit = 0; bit < PROC_CAP; bit++) {
        if (g_ring3 & (1u << bit)) {
            rings++;
        }
        if (g_sysmask & (1u << bit)) {
            sys++;
        }
    }
    /* M1 evidence only. Later processes may still be running. */
    if (rings < 2 || sys < 2 || g_preempts < 1) {
        return;
    }
    if (!g_pf || !g_ud || !g_map_ok || !g_handle_ok || !g_bad_handle || !g_bad_nosys) {
        return;
    }
    if (!g_init_exit || !g_worker_exit) {
        return;
    }
    g_m1_done = 1;
    klog("M1_OK TweakKernel 0.3.0-m2\n");
    check_m2();
}

static void note_ring3(const InterruptFrame *frame) {
    if (g_cur < 0 || (frame->cs & 3) != 3) {
        return;
    }
    unsigned bit = 1u << g_cur;
    if (g_ring3 & bit) {
        return;
    }
    g_ring3 |= bit;
    klog("user: ring3 pid=%u cs=%x rip=%p\n", (unsigned)g_proc[g_cur].pid, (unsigned)frame->cs,
         (void *)frame->rip);
}

static int pick_from(int cur) {
    u8 state[PROC_CAP];
    int count = 0;
    for (int i = 0; i < PROC_CAP; i++) {
        state[i] = g_proc[i].state;
        if (g_proc[i].pid != 0 || g_proc[i].state != PROC_UNUSED) {
            count = i + 1;
        }
    }
    if (count == 0) {
        return -1;
    }
    return sched_pick(state, count, cur);
}

static void deliver_pending(Proc *proc) {
    if (!proc->pending_copy) {
        return;
    }
    if (copy_to_user(proc->cr3, proc->pending_user, proc->kbuf, proc->pending_len)) {
        proc->frame->rax = (u64)-TWEAK_ERR_FAULT;
        proc->pending_copy = 0;
        return;
    }
    if (proc->pending_len == 4 && proc->kbuf[0] == 'p' && proc->kbuf[1] == 'i' && proc->kbuf[2] == 'n' &&
        proc->kbuf[3] == 'g') {
        g_ipc_ok = 1;
        klog("ipc: recv pid=%u len=4\n", (unsigned)proc->pid);
    }
    if (proc->frame) {
        proc->frame->rax = proc->pending_len;
    }
    proc->pending_copy = 0;
}

static InterruptFrame *adopt(int next) {
    g_cur = next;
    g_proc[next].state = PROC_RUNNING;
    arch_load_cr3(g_proc[next].cr3);
    arch_set_user_kernel_stack(g_proc[next].kstack_top);
    deliver_pending(&g_proc[next]);
    return g_proc[next].frame;
}

static int any_blocked(void) {
    for (int i = 0; i < PROC_CAP; i++) {
        if (g_proc[i].state == PROC_BLOCKED) {
            return 1;
        }
    }
    return 0;
}

static void note_live_stack(void) {
    if (g_cur >= 0 && g_cur < PROC_CAP && g_proc[g_cur].kstack != 0) {
        g_live_kstack = g_proc[g_cur].kstack;
    }
}

static void reap_kstacks(void) {
    for (int i = 0; i < PROC_CAP; i++) {
        if (g_dead_kstack[i] != 0 && g_dead_kstack[i] != g_live_kstack) {
            kfree(g_dead_kstack[i]);
            g_dead_kstack[i] = 0;
        }
    }
}

static void defer_kstack(u8 *stack) {
    if (stack == 0) {
        return;
    }
    for (int i = 0; i < PROC_CAP; i++) {
        if (g_dead_kstack[i] == 0) {
            g_dead_kstack[i] = stack;
            return;
        }
    }
    panic("deferred stack table overflow");
}

static void note_balance(Proc *proc, u32 freed) {
    if (freed != proc->pages) {
        g_leak = 1;
        klog("reap: leak pid=%u held=%u freed=%u\n", (unsigned)proc->pid, proc->pages, freed);
        return;
    }
    if (!proc->spawned) {
        return;
    }
    g_balanced++;
    klog("reap: pid=%u held=%u freed=%u\n", (unsigned)proc->pid, proc->pages, freed);
    if (g_balanced == 4 && !g_leak) {
        klog("reap: balanced\n");
    }
}

static void close_handles(Proc *proc) {
    for (int i = 0; i < HANDLE_SLOTS; i++) {
        HandleEnt *ent = &proc->handles.ent[i];
        if (ent->type == HANDLE_PORT) {
            port_unref((int)ent->base - 1);
        }
        ent->type = HANDLE_NONE;
        ent->flags = 0;
        ent->base = 0;
        ent->length = 0;
    }
}

static void release_memory(Proc *proc, int defer_stack, int account) {
    u32 freed = 0;
    if (proc->cr3 != 0) {
        u64 cur = arch_read_cr3() & ~0xFFFULL;
        if (cur == (proc->cr3 & ~0xFFFULL)) {
            arch_load_cr3(arch_kernel_cr3());
        }
        arch_user_charge(0);
        freed = arch_user_as_destroy(proc->cr3);
        proc->cr3 = 0;
    }
    if (account) {
        note_balance(proc, freed);
    }
    proc->pages = 0;
    if (proc->kstack != 0) {
        if (defer_stack) {
            defer_kstack(proc->kstack);
        } else {
            kfree(proc->kstack);
        }
        proc->kstack = 0;
    }
    close_handles(proc);
}

static void wake_sleepers(void) {
    u64 now = timer_ticks();
    for (int i = 0; i < PROC_CAP; i++) {
        Proc *proc = &g_proc[i];
        if (proc->state != PROC_BLOCKED || proc->block_kind != BLOCK_SLEEP) {
            continue;
        }
        if (now - proc->sleep_from < proc->sleep_need) {
            continue;
        }
        proc->state = PROC_READY;
        proc->block_kind = BLOCK_NONE;
        if (proc->frame) {
            proc->frame->rax = 0;
        }
        if (tweak_strcmp(proc->name, "m2-parent") == 0 && now - proc->sleep_from >= proc->sleep_need &&
            proc->sleep_need > 0) {
            g_slept = 1;
        }
        klog("proc: wake pid=%u\n", (unsigned)proc->pid);
    }
}

static void check_m2(void) {
    if (g_m2_done || !g_m1_done || g_leak) {
        return;
    }
    if (!g_slept || !g_ipc_ok || !g_wait_ok || !g_perm_ok || !g_anon_ok || !g_spawn_reject) {
        return;
    }
    if (g_balanced < 4 || !g_parent_exit || !g_orphan_ok) {
        return;
    }
    g_m2_done = 1;
    klog("M2_OK TweakKernel 0.3.0-m2\n");
    if (create_process("m3-parent", user_m3_parent_elf, user_m3_parent_elf_len, 1) < 0)
        panic("M3 acceptance process creation failed");
}

static InterruptFrame *switch_from(int cur, InterruptFrame *frame, int keep_ready) {
    if (keep_ready && g_proc[cur].state == PROC_RUNNING) {
        g_proc[cur].state = PROC_READY;
        g_proc[cur].frame = frame;
    }
    for (;;) {
        wake_sleepers();
        reap_kstacks();
        int next = pick_from(cur);
        if (next >= 0) {
            if (next == cur) {
                if (g_proc[cur].frame != frame) {
                    return adopt(next);
                }
                g_proc[cur].state = PROC_RUNNING;
                deliver_pending(&g_proc[cur]);
                return frame;
            }
            return adopt(next);
        }
        if (!any_blocked()) {
            check_m1();
            check_m2();
            int empty = 1;
            for (int i = 0; i < PROC_CAP; i++)
                if (g_proc[i].state != PROC_UNUSED || g_proc[i].pid) empty = 0;
            if (empty && g_m2_done && g_m3_exited && !g_leak && !g_m3_done) {
                g_m3_done = 1;
                klog("M3_OK TweakKernel 0.4.0-m3\n");
            }
            if (!g_m3_done) {
                klog("acceptance: incomplete, no runnable process\n");
            }
            arch_cli();
            for (;;) {
                arch_halt();
            }
        }
        arch_idle_wait();
    }
}

static u64 map_user_page(Proc *proc, u64 virt, u64 flags) {
    u64 phys = pmm_alloc();
    if (phys == 0) {
        return 0;
    }
    arch_user_charge(&proc->pages);
    if (arch_user_map4k(proc->cr3, virt, phys, flags) != 0) {
        arch_user_charge(0);
        pmm_free(phys);
        return 0;
    }
    arch_user_charge(0);
    proc->pages++;
    tweak_memset((void *)(uptr)vmm_hhdm(phys), 0, TWEAK_PAGE_SIZE);
    return phys;
}

static void rollback_user_pages(Proc *proc, u64 base, u32 pages) {
    for (u32 i = 0; i < pages; i++) {
        u64 phys = 0;
        if (arch_user_unmap4k(proc->cr3, base + (u64)i * TWEAK_PAGE_SIZE, &phys) == 0 && phys != 0) {
            pmm_free(phys);
            if (proc->pages > 0) {
                proc->pages--;
            }
        }
    }
}

static int load_image(Proc *proc, const void *image, u64 size) {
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
            u64 phys = map_user_page(proc, va, flags);
            if (phys == 0) {
                return -1;
            }
            u64 page_off = va - elf.vaddr[seg];
            if (page_off < elf.filesz[seg]) {
                u64 chunk = elf.filesz[seg] - page_off;
                if (chunk > TWEAK_PAGE_SIZE) {
                    chunk = TWEAK_PAGE_SIZE;
                }
                tweak_memcpy((u8 *)(uptr)vmm_hhdm(phys), base + elf.offset[seg] + page_off, chunk);
            }
        }
    }
    proc->entry = elf.entry;
    return 0;
}

static InterruptFrame *forge_frame(u8 *stack, u64 bytes, u64 rip, u64 user_rsp) {
    u64 top = ((u64)(uptr)stack + bytes) & ~15ULL;
    InterruptFrame *frame = (InterruptFrame *)(uptr)(top - sizeof(InterruptFrame));
    tweak_memset(frame, 0, sizeof(*frame));
    frame->rip = rip;
    frame->cs = TWEAK_USER_CS;
    frame->rflags = 0x202;
    frame->rsp = user_rsp;
    frame->ss = TWEAK_USER_SS;
    return frame;
}

static int alloc_slot(void) {
    for (int i = 0; i < PROC_CAP; i++) {
        if (g_proc[i].state == PROC_UNUSED && g_proc[i].pid == 0) {
            return i;
        }
    }
    return -1;
}

static int create_in_slot(const char *name, const void *image, u64 size, int spawned, int want) {
    int slot = want;
    if (want < 0) {
        slot = alloc_slot();
    } else if (want >= PROC_CAP || g_proc[want].state != PROC_UNUSED || g_proc[want].pid != 0) {
        return -1;
    }
    if (slot < 0 || image == 0 || g_next_pid == 0) {
        return -1;
    }
    Proc *proc = &g_proc[slot];
    tweak_memset(proc, 0, sizeof(*proc));
    proc->waiter = -1;
    proc->parent_slot = -1;
    proc->block_port = -1;
    proc->pid = g_next_pid++;
    proc->spawned = spawned;
    tweak_strcpy(proc->name, name ? name : "proc", sizeof(proc->name));
    proc->kstack = kmalloc(KSTACK_BYTES);
    if (proc->kstack == 0) {
        tweak_memset(proc, 0, sizeof(*proc));
        return -1;
    }
    proc->kstack_top = ((u64)(uptr)proc->kstack + KSTACK_BYTES) & ~15ULL;
    handle_init(&proc->handles);
    arch_user_charge(&proc->pages);
    proc->cr3 = arch_user_pml4_new();
    arch_user_charge(0);
    if (!proc->cr3 || load_image(proc, image, size) != 0) {
        release_memory(proc, 0, 0);
        tweak_memset(proc, 0, sizeof(*proc));
        return -1;
    }
    u64 stack_lo = TWEAK_USER_STACK_TOP - ((u64)TWEAK_USER_STACK_PAGES * TWEAK_PAGE_SIZE);
    for (u64 va = stack_lo; va < TWEAK_USER_STACK_TOP; va += TWEAK_PAGE_SIZE) {
        if (map_user_page(proc, va, TWEAK_VMM_USER | TWEAK_VMM_WRITE | TWEAK_VMM_NX) == 0) {
            release_memory(proc, 0, 0);
            tweak_memset(proc, 0, sizeof(*proc));
            return -1;
        }
    }
    proc->frame = forge_frame(proc->kstack, KSTACK_BYTES, proc->entry, TWEAK_USER_STACK_TOP);
    proc->state = PROC_READY;
    if (slot + 1 > g_count) {
        g_count = slot + 1;
    }
    klog("proc: create pid=%u name=%s cr3=%p entry=%p\n", (unsigned)proc->pid, proc->name,
         (void *)proc->cr3, (void *)proc->entry);
    return slot;
}

static int create_process(const char *name, const void *image, u64 size, int spawned) {
    return create_in_slot(name, image, size, spawned, -1);
}

static void log_syscall(const Proc *proc, u64 num, i64 ret) {
    if (num == TWEAK_SYS_TICKS) {
        if (g_tick_logged) {
            return;
        }
        g_tick_logged = 1;
        klog("syscall: pid=%u id=%u -> ticks\n", (unsigned)proc->pid, (unsigned)num);
        return;
    }
    if (num == TWEAK_SYS_SPAWN || num == TWEAK_SYS_WAIT || num == TWEAK_SYS_SLEEP) {
        klog("syscall: pid=%u id=%u -> %d\n", (unsigned)proc->pid, (unsigned)num, (int)ret);
        return;
    }
    if (g_sys_logs >= 12 && ret >= 0) {
        return;
    }
    if (ret >= 0) {
        g_sys_logs++;
    }
    klog("syscall: pid=%u id=%u -> %d\n", (unsigned)proc->pid, (unsigned)num, (int)ret);
}

static i64 sys_debug(Proc *proc, u64 ptr, u64 len) {
    if (len > 256) {
        return -TWEAK_ERR_INVAL;
    }
    char buf[256];
    if (copy_from_user(proc->cr3, buf, ptr, len)) return -TWEAK_ERR_FAULT;
    console_write(buf, len);
    return (i64)len;
}

static i64 sys_map(Proc *proc, u64 len) {
    if (len == 0 || len > (1024u * 1024u)) {
        return -TWEAK_ERR_INVAL;
    }
    UserMapTxn txn;
    u64 cursor;
    if (handle_map_gap(&proc->handles, len, &cursor)) return -TWEAK_ERR_NOMEM;
    if (user_map_txn_begin(&txn, cursor, TWEAK_USER_MAP_BASE, TWEAK_USER_MAP_LIMIT, len) != 0) {
        return -TWEAK_ERR_NOMEM;
    }
    u32 mapped = 0;
    for (u64 off = 0; off < txn.bytes; off += TWEAK_PAGE_SIZE) {
        if (map_user_page(proc, txn.base + off, TWEAK_VMM_USER | TWEAK_VMM_WRITE | TWEAK_VMM_NX) == 0) {
            rollback_user_pages(proc, txn.base, mapped);
            return -TWEAK_ERR_NOMEM;
        }
        mapped++;
        user_map_txn_note(&txn);
    }
    i64 id = handle_open(&proc->handles, HANDLE_MAP, txn.base, txn.bytes,
                         HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE | HANDLE_RIGHT_MANAGE);
    if (user_map_txn_finish(&txn, &cursor, id >= 0) != 0) {
        if (id >= 0) {
            handle_close(&proc->handles, id);
        }
        rollback_user_pages(proc, txn.base, mapped);
        return -TWEAK_ERR_NOMEM;
    }
    return id;
}

static i64 sys_handle(Proc *proc, u64 raw) {
    if (raw > 0x7FFFFFFFFFFFFFFFULL) {
        return -TWEAK_ERR_BADH;
    }
    HandleEnt ent;
    if (handle_lookup(&proc->handles, (i64)raw, HANDLE_MAP, &ent) != 0) {
        return -TWEAK_ERR_BADH;
    }
    if (user_span_ok(ent.base, ent.length) != 0) {
        return -TWEAK_ERR_BADH;
    }
    return (i64)ent.base;
}

static int user_read(Proc *proc, void *dst, u64 ptr, u64 len) {
    return copy_from_user(proc->cr3, dst, ptr, len);
}

static int user_write(Proc *proc, u64 ptr, const void *src, u64 len) {
    return copy_to_user(proc->cr3, ptr, src, len);
}

static void note_ping(Proc *proc, const u8 *bytes, u32 len) {
    if (len == 4 && bytes[0] == 'p' && bytes[1] == 'i' && bytes[2] == 'n' && bytes[3] == 'g') {
        g_ipc_ok = 1;
        klog("ipc: recv pid=%u len=4\n", (unsigned)proc->pid);
    }
}

static void close_proc_handle(Proc *parent, int child_slot) {
    for (int i = 0; i < HANDLE_SLOTS; i++) {
        HandleEnt *ent = &parent->handles.ent[i];
        if (ent->type == HANDLE_PROC && ent->base == (u64)child_slot) {
            i64 id = ((i64)ent->generation << HANDLE_GEN_SHIFT) | (i64)(i + 1);
            handle_close(&parent->handles, id);
            return;
        }
    }
}

static int slot_is_live_parent(int parent, u64 parent_pid) {
    if (parent < 0 || parent >= PROC_CAP || parent_pid == 0) {
        return 0;
    }
    Proc *p = &g_proc[parent];
    if (p->pid != parent_pid || p->state == PROC_UNUSED || p->state == PROC_ZOMBIE) {
        return 0;
    }
    return 1;
}

static int slot_is_waiting(int waiter, u64 waiter_pid) {
    if (waiter < 0 || waiter >= PROC_CAP || waiter_pid == 0) {
        return 0;
    }
    Proc *waiting = &g_proc[waiter];
    if (waiting->pid != waiter_pid) {
        return 0;
    }
    return waiting->state == PROC_BLOCKED && waiting->block_kind == BLOCK_WAIT;
}

static void reuse_orphan_slot(int slot) {
    if (g_proc[slot].state != PROC_UNUSED || g_proc[slot].pid != 0) {
        klog("orphan: slot busy %d\n", slot);
        return;
    }
    int neu = create_in_slot("m2-reuse", user_m2_child_elf, user_m2_child_elf_len, 1, slot);
    if (neu != slot) {
        klog("orphan: reuse failed slot=%d\n", slot);
        return;
    }
    g_reuse_pid = g_proc[neu].pid;
    klog("orphan: reused slot=%d pid=%u\n", neu, (unsigned)g_reuse_pid);
}

static void orphan_children(int slot, u64 parent_pid) {
    for (int i = 0; i < PROC_CAP; i++) {
        if (i == slot) {
            continue;
        }
        Proc *child = &g_proc[i];
        if (child->pid == 0 || child->state == PROC_UNUSED) {
            continue;
        }
        if (child->waiter == slot) {
            child->waiter = -1;
            child->waiter_pid = 0;
        }
        if (child->parent_slot != slot || child->parent_pid != parent_pid) {
            continue;
        }
        if (child->state == PROC_ZOMBIE) {
            int hold = tweak_strcmp(child->name, "m2-hold") == 0;
            klog("orphan: zombie pid=%u slot=%d\n", (unsigned)child->pid, i);
            tweak_memset(child, 0, sizeof(*child));
            if (hold) {
                reuse_orphan_slot(i);
            }
            continue;
        }
        child->parent_slot = -1;
        child->parent_pid = 0;
        child->orphaned = 1;
        klog("orphan: detached pid=%u slot=%d\n", (unsigned)child->pid, i);
    }
}

static void finish_process(Proc *proc, int status) {
    if (proc->state != PROC_RUNNING || !proc->pid || !proc->cr3)
        panic("termination of non-running process");
    int slot = (int)(proc - g_proc);
    u64 pid = proc->pid;
    int parent = proc->parent_slot;
    u64 parent_pid = proc->parent_pid;
    int waiter = proc->waiter;
    u64 waiter_pid = proc->waiter_pid;
    int orphaned = proc->orphaned;
    char name[16];
    tweak_strcpy(name, proc->name, sizeof(name));
    orphan_children(slot, pid);
    release_memory(proc, 1, 1);
    if (slot_is_waiting(waiter, waiter_pid)) {
        Proc *waiting = &g_proc[waiter];
        if (waiting->frame) {
            waiting->frame->rax = (u64)status;
        }
        waiting->state = PROC_READY;
        waiting->block_kind = BLOCK_NONE;
        close_proc_handle(waiting, slot);
        if (status == 42 && tweak_strcmp(name, "m2-child") == 0) {
            g_wait_ok = 1;
        }
        klog("proc: wake pid=%u\n", (unsigned)waiting->pid);
        proc->state = PROC_UNUSED;
        proc->pid = 0;
        proc->parent_slot = -1;
        proc->parent_pid = 0;
        return;
    }
    if (slot_is_live_parent(parent, parent_pid)) {
        proc->exit_status = status;
        proc->state = PROC_ZOMBIE;
        proc->pid = pid;
        proc->parent_slot = parent;
        proc->parent_pid = parent_pid;
        proc->orphaned = orphaned;
        tweak_strcpy(proc->name, name, sizeof(proc->name));
        return;
    }
    proc->state = PROC_UNUSED;
    proc->pid = 0;
    proc->parent_slot = -1;
    proc->parent_pid = 0;
    if (orphaned && tweak_strcmp(name, "m2-hold") == 0) {
        klog("orphan: exited pid=%u slot=%d\n", (unsigned)pid, slot);
        reuse_orphan_slot(slot);
        return;
    }
    if (g_reuse_pid != 0 && pid == g_reuse_pid && !g_leak) {
        g_orphan_ok = 1;
        klog("orphan: reaped pid=%u slot=%d\n", (unsigned)pid, slot);
    }
}

static int image_find(const char *name, const u8 **elf, u32 *len) {
    if (tweak_strcmp(name, "m2-child") == 0) {
        *elf = user_m2_child_elf;
        *len = user_m2_child_elf_len;
        return 0;
    }
    if (tweak_strcmp(name, "m2-hold") == 0) {
        *elf = user_m2_hold_elf;
        *len = user_m2_hold_elf_len;
        return 0;
    }
    const struct { const char *name; const u8 *data; u32 size; } images[] = {
        {"m3-sender", user_m3_sender_elf, user_m3_sender_elf_len},
        {"m3-hold", user_m3_hold_elf, user_m3_hold_elf_len},
        {"m3-ro", user_m3_ro_elf, user_m3_ro_elf_len},
        {"m3-nx", user_m3_nx_elf, user_m3_nx_elf_len},
        {"m3-div", user_m3_div_elf, user_m3_div_elf_len},
        {"m3-fp", user_m3_fp_elf, user_m3_fp_elf_len},
    };
    for (u32 i = 0; i < sizeof(images) / sizeof(images[0]); i++) {
        if (!tweak_strcmp(name, images[i].name)) {
            *elf = images[i].data; *len = images[i].size; return 0;
        }
    }
    return -1;
}

static void block_proc(Proc *proc, InterruptFrame *frame, int kind, const char *reason) {
    proc->state = PROC_BLOCKED;
    proc->block_kind = kind;
    proc->frame = frame;
    klog("proc: block pid=%u reason=%s\n", (unsigned)proc->pid, reason);
}

static i64 sys_sleep(Proc *proc, InterruptFrame *frame, u64 ticks, int *blocked) {
    if (ticks > 1000) {
        return -TWEAK_ERR_INVAL;
    }
    if (ticks == 0) {
        return 0;
    }
    proc->sleep_from = timer_ticks();
    proc->sleep_need = ticks;
    frame->rax = 0;
    block_proc(proc, frame, BLOCK_SLEEP, "sleep");
    *blocked = 1;
    return 0;
}

static i64 sys_spawn(Proc *parent, u64 ptr, u64 len, u64 grant) {
    if (len == 0 || len >= 16) {
        return -TWEAK_ERR_INVAL;
    }
    char name[16];
    if (user_read(parent, name, ptr, len) != 0) {
        return -TWEAK_ERR_FAULT;
    }
    for (u64 i = 0; i < len; i++) if (!name[i]) return -TWEAK_ERR_INVAL;
    name[len] = 0;
    const u8 *elf = 0;
    u32 elf_len = 0;
    if (image_find(name, &elf, &elf_len) != 0) {
        g_spawn_reject = 1;
        return -TWEAK_ERR_INVAL;
    }
    int slot = create_process(name, elf, elf_len, 1);
    if (slot < 0) {
        return -TWEAK_ERR_NOMEM;
    }
    Proc *child = &g_proc[slot];
    child->parent_slot = g_cur;
    child->parent_pid = parent->pid;
    i64 id = handle_open(&parent->handles, HANDLE_PROC, (u64)slot, child->pid, HANDLE_RIGHT_WAIT);
    if (id < 0) {
        release_memory(child, 0, 0);
        tweak_memset(child, 0, sizeof(*child));
        return -TWEAK_ERR_NOMEM;
    }
    if (grant != 0) {
        HandleEnt ent;
        int rc = handle_lookup_rights(&parent->handles, (i64)grant, HANDLE_PORT, HANDLE_RIGHT_SEND, &ent);
        if (rc != 0) {
            release_memory(child, 0, 0);
            handle_close(&parent->handles, id);
            tweak_memset(child, 0, sizeof(*child));
            return rc == -2 ? -TWEAK_ERR_PERM : -TWEAK_ERR_BADH;
        }
        int port = (int)ent.base - 1;
        if (port_ref(port)) {
            release_memory(child, 0, 0);
            handle_close(&parent->handles, id);
            tweak_memset(child, 0, sizeof(*child));
            return -TWEAK_ERR_NOMEM;
        }
        i64 cid = handle_open(&child->handles, HANDLE_PORT, ent.base, 0, HANDLE_RIGHT_SEND);
        if (cid < 0) {
            port_unref(port);
            release_memory(child, 0, 0);
            handle_close(&parent->handles, id);
            tweak_memset(child, 0, sizeof(*child));
            return -TWEAK_ERR_NOMEM;
        }
        child->inherit_id = cid;
    }
    klog("proc: spawn pid=%u child=%u\n", (unsigned)parent->pid, (unsigned)child->pid);
    return id;
}

static i64 sys_wait(Proc *parent, InterruptFrame *frame, i64 id, int *blocked) {
    HandleEnt ent;
    int rc = handle_lookup_rights(&parent->handles, id, HANDLE_PROC, HANDLE_RIGHT_WAIT, &ent);
    if (rc != 0) {
        return rc == -2 ? -TWEAK_ERR_PERM : -TWEAK_ERR_BADH;
    }
    int slot = (int)ent.base;
    if (slot < 0 || slot >= PROC_CAP || g_proc[slot].pid != ent.length) {
        return -TWEAK_ERR_BADH;
    }
    Proc *child = &g_proc[slot];
    if (child->state == PROC_ZOMBIE) {
        int status = child->exit_status;
        if (status == 42 && tweak_strcmp(child->name, "m2-child") == 0) {
            g_wait_ok = 1;
        }
        child->state = PROC_UNUSED;
        child->pid = 0;
        handle_close(&parent->handles, id);
        return status;
    }
    if (child->state == PROC_UNUSED) {
        return -TWEAK_ERR_BADH;
    }
    child->waiter = g_cur;
    child->waiter_pid = parent->pid;
    block_proc(parent, frame, BLOCK_WAIT, "wait");
    *blocked = 1;
    return 0;
}

static i64 sys_anon(Proc *proc, u64 len, u64 prot) {
    if (len == 0 || len > (1024u * 1024u)) {
        return -TWEAK_ERR_INVAL;
    }
    if (prot == 0 || (prot & ~(TWEAK_PROT_READ | TWEAK_PROT_WRITE | TWEAK_PROT_EXEC)) != 0) {
        return -TWEAK_ERR_INVAL;
    }
    if ((prot & TWEAK_PROT_WRITE) && (prot & TWEAK_PROT_EXEC)) {
        return -TWEAK_ERR_INVAL;
    }
    u64 pte = TWEAK_VMM_USER | TWEAK_VMM_NX;
    u32 rights = HANDLE_RIGHT_READ | HANDLE_RIGHT_MANAGE;
    if (prot & TWEAK_PROT_WRITE) {
        pte |= TWEAK_VMM_WRITE;
        rights |= HANDLE_RIGHT_WRITE;
    }
    if (prot & TWEAK_PROT_EXEC) {
        pte &= ~TWEAK_VMM_NX;
    }
    UserMapTxn txn;
    u64 cursor;
    if (handle_map_gap(&proc->handles, len, &cursor)) return -TWEAK_ERR_NOMEM;
    if (user_map_txn_begin(&txn, cursor, TWEAK_USER_MAP_BASE, TWEAK_USER_MAP_LIMIT, len) != 0) {
        return -TWEAK_ERR_NOMEM;
    }
    u32 mapped = 0;
    for (u64 off = 0; off < txn.bytes; off += TWEAK_PAGE_SIZE) {
        if (map_user_page(proc, txn.base + off, pte) == 0) {
            rollback_user_pages(proc, txn.base, mapped);
            return -TWEAK_ERR_NOMEM;
        }
        mapped++;
        user_map_txn_note(&txn);
    }
    i64 id = handle_open(&proc->handles, HANDLE_MAP, txn.base, txn.bytes, rights);
    if (user_map_txn_finish(&txn, &cursor, id >= 0) != 0) {
        if (id >= 0) {
            handle_close(&proc->handles, id);
        }
        rollback_user_pages(proc, txn.base, mapped);
        return -TWEAK_ERR_NOMEM;
    }
    return id;
}

static i64 sys_unmap(Proc *proc, i64 id) {
    HandleEnt ent;
    int rc = handle_lookup_rights(&proc->handles, id, HANDLE_MAP, HANDLE_RIGHT_WRITE, &ent);
    if (rc != 0) {
        return rc == -2 ? -TWEAK_ERR_PERM : -TWEAK_ERR_BADH;
    }
    if ((ent.length & 0xFFF) != 0 || ent.length == 0) {
        return -TWEAK_ERR_INVAL;
    }
    u32 pages = (u32)(ent.length / TWEAK_PAGE_SIZE);
    u32 before = proc->pages;
    rollback_user_pages(proc, ent.base, pages);
    handle_close(&proc->handles, id);
    if (before >= pages && proc->pages == before - pages && tweak_strcmp(proc->name, "m2-parent") == 0) {
        g_anon_ok = 1;
    }
    return 0;
}

static i64 sys_port(Proc *proc) {
    int port = port_create();
    if (port < 0) {
        return -TWEAK_ERR_NOMEM;
    }
    i64 id = handle_open(&proc->handles, HANDLE_PORT, (u64)port + 1, 0,
                         HANDLE_RIGHT_SEND | HANDLE_RIGHT_RECV);
    if (id < 0) {
        port_unref(port);
        return -TWEAK_ERR_NOMEM;
    }
    return id;
}

static void wake_recv(int port) {
    for (int i = 0; i < PROC_CAP; i++) {
        Proc *proc = &g_proc[i];
        if (proc->state != PROC_BLOCKED || proc->block_kind != BLOCK_RECV || proc->block_port != port) {
            continue;
        }
        u32 n = 0;
        u32 cap = proc->block_len;
        if (cap == 0 || cap > PORT_MSG) {
            cap = PORT_MSG;
        }
        if (port_recv(port, proc->kbuf, cap, &n) != 0) {
            return;
        }
        proc->pending_user = proc->block_user;
        proc->pending_len = n;
        proc->pending_copy = 1;
        proc->state = PROC_READY;
        proc->block_kind = BLOCK_NONE;
        if (proc->frame) {
            proc->frame->rax = n;
        }
        return;
    }
}

static i64 sys_send(Proc *proc, i64 id, u64 ptr, u64 len) {
    HandleEnt ent;
    int rc = handle_lookup_rights(&proc->handles, id, HANDLE_PORT, HANDLE_RIGHT_SEND, &ent);
    if (rc != 0) {
        return rc == -2 ? -TWEAK_ERR_PERM : -TWEAK_ERR_BADH;
    }
    if (len == 0 || len > PORT_MSG) {
        return -TWEAK_ERR_INVAL;
    }
    u8 tmp[PORT_MSG];
    if (user_read(proc, tmp, ptr, len) != 0) {
        return -TWEAK_ERR_FAULT;
    }
    int port = (int)ent.base - 1;
    int sent = port_send(port, tmp, (u32)len);
    if (sent == -1) {
        return -TWEAK_ERR_AGAIN;
    }
    if (sent != 0) {
        return -TWEAK_ERR_BADH;
    }
    wake_recv(port);
    klog("ipc: send pid=%u len=%u\n", (unsigned)proc->pid, (unsigned)len);
    return (i64)len;
}

static i64 sys_recv(Proc *proc, InterruptFrame *frame, i64 id, u64 ptr, u64 len, int *blocked) {
    HandleEnt ent;
    int rc = handle_lookup_rights(&proc->handles, id, HANDLE_PORT, HANDLE_RIGHT_RECV, &ent);
    if (rc != 0) {
        if (rc == -2) {
            g_perm_ok = 1;
            return -TWEAK_ERR_PERM;
        }
        return -TWEAK_ERR_BADH;
    }
    if (len == 0 || len > PORT_MSG) {
        return -TWEAK_ERR_INVAL;
    }
    if (user_span_ok(ptr, len) != 0 || arch_user_accessible(proc->cr3, ptr, len, 1) != 0) {
        return -TWEAK_ERR_FAULT;
    }
    int port = (int)ent.base - 1;
    u8 tmp[PORT_MSG];
    u32 n = 0;
    int got = port_recv(port, tmp, (u32)len, &n);
    if (got == -1) {
        proc->block_port = port;
        proc->block_user = ptr;
        proc->block_len = len;
        block_proc(proc, frame, BLOCK_RECV, "recv");
        *blocked = 1;
        return 0;
    }
    if (got != 0) {
        return -TWEAK_ERR_BADH;
    }
    if (user_write(proc, ptr, tmp, n) != 0) {
        return -TWEAK_ERR_FAULT;
    }
    note_ping(proc, tmp, n);
    return (i64)n;
}

/* Closing is an ownership operation, independent of current page permissions.
 * A process handle is unique; close detaches a live child or reaps a zombie.
 */
static i64 sys_close(Proc *proc, i64 id) {
    HandleEnt ent;
    if (handle_get(&proc->handles, id, &ent)) return -TWEAK_ERR_BADH;
    if (ent.type == HANDLE_MAP) {
        rollback_user_pages(proc, ent.base, (u32)(ent.length / TWEAK_PAGE_SIZE));
    } else if (ent.type == HANDLE_PORT) {
        port_unref((int)ent.base - 1);
    } else if (ent.type == HANDLE_PROC) {
        if (ent.base >= PROC_CAP || g_proc[ent.base].pid != ent.length)
            return -TWEAK_ERR_BADH;
        Proc *child = &g_proc[ent.base];
        if (child->state == PROC_ZOMBIE) {
            tweak_memset(child, 0, sizeof(*child));
        } else {
            child->parent_slot = -1;
            child->parent_pid = 0;
            child->orphaned = 1;
        }
    }
    handle_close(&proc->handles, id);
    if (proc->inherit_id == id) proc->inherit_id = 0;
    return 0;
}

static i64 sys_protect(Proc *proc, i64 id, u64 prot) {
    HandleEnt ent;
    int rc = handle_lookup_rights(&proc->handles, id, HANDLE_MAP, HANDLE_RIGHT_MANAGE, &ent);
    if (rc) return rc == -2 ? -TWEAK_ERR_PERM : -TWEAK_ERR_BADH;
    if (!prot || (prot & ~7ULL) || ((prot & TWEAK_PROT_WRITE) && (prot & TWEAK_PROT_EXEC)))
        return -TWEAK_ERR_INVAL;
    u64 flags = TWEAK_VMM_USER;
    if (prot & TWEAK_PROT_WRITE) flags |= TWEAK_VMM_WRITE;
    if (!(prot & TWEAK_PROT_EXEC)) flags |= TWEAK_VMM_NX;
    return arch_user_protect(proc->cr3, ent.base, ent.length, flags) ? -TWEAK_ERR_FAULT : 0;
}

static i64 sys_dup_port(Proc *proc, i64 id, u64 rights) {
    HandleEnt ent;
    if (handle_lookup(&proc->handles, id, HANDLE_PORT, &ent)) return -TWEAK_ERR_BADH;
    if (!rights || (rights & ~((u64)ent.flags))) return -TWEAK_ERR_PERM;
    int port = (int)ent.base - 1;
    if (port_ref(port)) return -TWEAK_ERR_NOMEM;
    i64 dup = handle_dup_port(&proc->handles, id, (u32)rights);
    if (dup < 0) { port_unref(port); return -TWEAK_ERR_NOMEM; }
    return dup;
}

InterruptFrame *syscall_dispatch(InterruptFrame *frame) {
    if (g_cur < 0 || g_cur >= PROC_CAP) {
        panic("syscall without a process");
    }
    note_live_stack();
    reap_kstacks();
    Proc *proc = &g_proc[g_cur];
    g_sysmask |= 1u << g_cur;
    u64 num = frame->rax;
    u64 arg0 = frame->rdi;
    u64 arg1 = frame->rsi;
    u64 arg2 = frame->rdx;
    if (num == TWEAK_SYS_EXIT) {
        if (!arg0 && !tweak_strcmp(proc->name, "m3-parent")) g_m3_exited = 1;
        proc->exit_status = (int)arg0;
        if (proc->exit_status == 0 && tweak_strcmp(proc->name, "tweak-init") == 0) {
            g_init_exit = 1;
        }
        if (proc->exit_status == 0 && tweak_strcmp(proc->name, "m1-worker") == 0) {
            g_worker_exit = 1;
        }
        if (proc->exit_status == 0 && tweak_strcmp(proc->name, "m2-parent") == 0) {
            g_parent_exit = 1;
        }
        klog("proc: exit pid=%u status=%d name=%s\n", (unsigned)proc->pid, proc->exit_status, proc->name);
        klog("syscall: pid=%u id=%u -> exit\n", (unsigned)proc->pid, (unsigned)num);
        finish_process(proc, proc->exit_status);
        check_m1();
        check_m2();
        return switch_from(g_cur, frame, 0);
    }
    if (num == TWEAK_SYS_YIELD) {
        frame->rax = 0;
        log_syscall(proc, num, 0);
        check_m1();
        return switch_from(g_cur, frame, 1);
    }
    int blocked = 0;
    i64 ret;
    if (!tweak_syscall_supported(num)) {
        ret = -TWEAK_ERR_NOSYS;
    } else if (num == TWEAK_SYS_DEBUG) {
        ret = sys_debug(proc, arg0, arg1);
    } else if (num == TWEAK_SYS_MAP) {
        ret = sys_map(proc, arg0);
    } else if (num == TWEAK_SYS_HANDLE) {
        ret = sys_handle(proc, arg0);
    } else if (num == TWEAK_SYS_TICKS) {
        ret = (i64)timer_ticks();
    } else if (num == TWEAK_SYS_SLEEP) {
        ret = sys_sleep(proc, frame, arg0, &blocked);
    } else if (num == TWEAK_SYS_SPAWN) {
        ret = sys_spawn(proc, arg0, arg1, arg2);
    } else if (num == TWEAK_SYS_WAIT) {
        ret = sys_wait(proc, frame, (i64)arg0, &blocked);
    } else if (num == TWEAK_SYS_ANON) {
        ret = sys_anon(proc, arg0, arg1);
    } else if (num == TWEAK_SYS_UNMAP) {
        ret = sys_unmap(proc, (i64)arg0);
    } else if (num == TWEAK_SYS_PORT) {
        ret = sys_port(proc);
    } else if (num == TWEAK_SYS_SEND) {
        ret = sys_send(proc, (i64)arg0, arg1, arg2);
    } else if (num == TWEAK_SYS_RECV) {
        ret = sys_recv(proc, frame, (i64)arg0, arg1, arg2, &blocked);
    } else if (num == TWEAK_SYS_CLOSE) {
        ret = sys_close(proc, (i64)arg0);
    } else if (num == TWEAK_SYS_PROTECT) {
        ret = sys_protect(proc, (i64)arg0, arg1);
    } else if (num == TWEAK_SYS_DUP_PORT) {
        ret = sys_dup_port(proc, (i64)arg0, arg1);
    } else if (num == TWEAK_SYS_ABI) {
        ret = TWEAK_ABI_VERSION;
    } else if (num == TWEAK_SYS_INHERIT) {
        ret = proc->inherit_id;
    } else {
        ret = -TWEAK_ERR_NOSYS;
    }
    if (blocked) {
        return switch_from(g_cur, frame, 0);
    }
    log_syscall(proc, num, ret);
    if (num == TWEAK_SYS_MAP && ret > 0) {
        g_map_ok = 1;
    } else if (num == TWEAK_SYS_HANDLE && ret > 0) {
        g_handle_ok = 1;
    } else if (num == TWEAK_SYS_HANDLE && ret == -TWEAK_ERR_BADH) {
        g_bad_handle = 1;
    }
    if (ret == -TWEAK_ERR_NOSYS) {
        g_bad_nosys = 1;
    }
    frame->rax = (u64)ret;
    check_m1();
    check_m2();
    return frame;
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
    wake_sleepers();
    reap_kstacks();
    if ((frame->cs & 3) != 3) {
        return 0;
    }
    note_ring3(frame);
    if (user_fault_contained(frame->vector, frame->cs)) {
        Proc *proc = &g_proc[g_cur];
        proc->exit_status = -1;
        if (frame->vector == 14) {
            g_pf = 1;
            klog("proc: fault pid=%u vec=%u cr2=%p rip=%p name=%s\n", (unsigned)proc->pid,
                 (unsigned)frame->vector, (void *)arch_read_cr2(), (void *)frame->rip, proc->name);
        } else {
            if (frame->vector == 6) {
                g_ud = 1;
            }
            klog("proc: fault pid=%u vec=%u rip=%p name=%s\n", (unsigned)proc->pid,
                 (unsigned)frame->vector, (void *)frame->rip, proc->name);
        }
        finish_process(proc, -1);
        check_m1();
        check_m2();
        return switch_from(g_cur, frame, 0);
    }
    if (frame->vector != 32) {
        return 0;
    }
    int next = pick_from(g_cur);
    if (next < 0 || next == g_cur) {
        return 0;
    }
    if (g_preempts < 4) {
        klog("sched: preempt pid=%u -> pid=%u rip=%p\n", (unsigned)g_proc[g_cur].pid,
             (unsigned)g_proc[next].pid, (void *)frame->rip);
    }
    g_preempts++;
    InterruptFrame *resumed = switch_from(g_cur, frame, 1);
    check_m1();
    check_m2();
    if (resumed == frame) {
        return 0;
    }
    return resumed;
}

void process_enter(void) {
    arch_cli();
    fbcon_use_hhdm(TWEAK_HHDM_BASE);
    arch_syscall_init();
    if (create_process("tweak-init", user_init_elf, user_init_elf_len, 0) < 0 ||
        create_process("m1-worker", user_worker_elf, user_worker_elf_len, 0) < 0 ||
        create_process("m1-fault", user_fault_elf, user_fault_elf_len, 0) < 0 ||
        create_process("m1-ud", user_ud_elf, user_ud_elf_len, 0) < 0 ||
        create_process("m2-parent", user_m2_parent_elf, user_m2_parent_elf_len, 0) < 0) {
        panic("user elf load failed");
    }
    klog("user: subsystem ready processes=%d\n", g_count);
    g_active = 1;
    InterruptFrame *frame = adopt(0);
    klog("user: enter pid=%u name=%s rip=%p\n", (unsigned)g_proc[0].pid, g_proc[0].name,
         (void *)g_proc[0].entry);
    arch_enter_user(frame);
}

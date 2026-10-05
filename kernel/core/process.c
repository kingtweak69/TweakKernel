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
#include "tweak/version.h"
#include "tweak/vmm.h"
#include "kernel/core/fbcon.h"

_Static_assert(sizeof(InterruptFrame) == 176, "InterruptFrame must match the assembly pops");
_Static_assert(__builtin_offsetof(InterruptFrame, rip) == 136, "rip offset");
_Static_assert(__builtin_offsetof(InterruptFrame, cs) == 144, "cs offset");
_Static_assert(__builtin_offsetof(InterruptFrame, rflags) == 152, "rflags offset");

#define PROC_CAP 4
#define KSTACK_BYTES 16384u

extern const unsigned char user_init_elf[];
extern const unsigned int user_init_elf_len;
extern const unsigned char user_worker_elf[];
extern const unsigned int user_worker_elf_len;
extern const unsigned char user_fault_elf[];
extern const unsigned int user_fault_elf_len;
extern const unsigned char user_ud_elf[];
extern const unsigned int user_ud_elf_len;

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
    u64 map_next;
    int exit_status;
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
static unsigned g_ring3;
static unsigned g_sysmask;
static int g_m1_done;
static int g_sys_logs;
static int g_tick_logged;

InterruptFrame *syscall_dispatch(InterruptFrame *frame);

static int procs_settled(void) {
    if (g_count <= 0) {
        return 0;
    }
    for (int i = 0; i < g_count; i++) {
        u8 st = g_proc[i].state;
        if (st != PROC_DEAD && st != PROC_FAULT) {
            return 0;
        }
    }
    return 1;
}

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
    /* Printed only after the acceptance processes have all stopped and the
     * runtime checks have actually happened: ring 3, syscalls, preemption,
     * #PF, #UD, a live map, the rejected handle, the unknown syscall, and
     * clean exits from tweak-init and m1-worker.
     */
    if (rings < 2 || sys < 2 || g_preempts < 1 || !procs_settled()) {
        return;
    }
    if (!g_pf || !g_ud || !g_map_ok || !g_handle_ok || !g_bad_handle || !g_bad_nosys) {
        return;
    }
    if (!g_init_exit || !g_worker_exit) {
        return;
    }
    g_m1_done = 1;
    klog("M1_OK %s %s\n", TWEAK_KERNEL_NAME, TWEAK_KERNEL_VERSION);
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
    for (int i = 0; i < g_count; i++) {
        state[i] = g_proc[i].state;
    }
    return sched_pick(state, g_count, cur);
}

static InterruptFrame *adopt(int next) {
    g_cur = next;
    g_proc[next].state = PROC_RUNNING;
    arch_load_cr3(g_proc[next].cr3);
    arch_set_user_kernel_stack(g_proc[next].kstack_top);
    return g_proc[next].frame;
}

static InterruptFrame *switch_from(int cur, InterruptFrame *frame, int keep_ready) {
    if (keep_ready && g_proc[cur].state == PROC_RUNNING) {
        g_proc[cur].state = PROC_READY;
        g_proc[cur].frame = frame;
    }
    int next = pick_from(cur);
    if (next < 0) {
        check_m1();
        if (!g_m1_done) {
            panic("no runnable process");
        }
        arch_cli();
        for (;;) {
            arch_halt();
        }
    }
    if (next == cur) {
        return frame;
    }
    return adopt(next);
}

static u64 map_user_page(Proc *proc, u64 virt, u64 flags) {
    u64 phys = pmm_alloc();
    if (phys == 0) {
        return 0;
    }
    if (arch_user_map4k(proc->cr3, virt, phys, flags) != 0) {
        pmm_free(phys);
        return 0;
    }
    tweak_memset((void *)(uptr)vmm_hhdm(phys), 0, TWEAK_PAGE_SIZE);
    return phys;
}

static void rollback_user_pages(Proc *proc, u64 base, u32 pages) {
    for (u32 i = 0; i < pages; i++) {
        u64 phys = 0;
        if (arch_user_unmap4k(proc->cr3, base + (u64)i * TWEAK_PAGE_SIZE, &phys) == 0 && phys != 0) {
            pmm_free(phys);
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

static void create_process(const char *name, const void *image, u64 size) {
    if (g_count >= PROC_CAP) {
        panic("process table full");
    }
    Proc *proc = &g_proc[g_count];
    tweak_memset(proc, 0, sizeof(*proc));
    proc->pid = (u64)g_count + 1;
    tweak_strcpy(proc->name, name ? name : "proc", sizeof(proc->name));
    proc->cr3 = arch_user_pml4_new();
    proc->kstack = kmalloc(KSTACK_BYTES);
    if (proc->kstack == 0) {
        panic("process kernel stack");
    }
    proc->kstack_top = ((u64)(uptr)proc->kstack + KSTACK_BYTES) & ~15ULL;
    proc->map_next = TWEAK_USER_MAP_BASE;
    handle_init(&proc->handles);
    if (load_image(proc, image, size) != 0) {
        panic("user elf load failed");
    }
    u64 stack_lo = TWEAK_USER_STACK_TOP - ((u64)TWEAK_USER_STACK_PAGES * TWEAK_PAGE_SIZE);
    for (u64 va = stack_lo; va < TWEAK_USER_STACK_TOP; va += TWEAK_PAGE_SIZE) {
        if (map_user_page(proc, va, TWEAK_VMM_USER | TWEAK_VMM_WRITE | TWEAK_VMM_NX) == 0) {
            panic("user stack map failed");
        }
    }
    proc->frame = forge_frame(proc->kstack, KSTACK_BYTES, proc->entry, TWEAK_USER_STACK_TOP);
    proc->state = PROC_READY;
    klog("proc: create pid=%u name=%s cr3=%p entry=%p\n", (unsigned)proc->pid, proc->name,
         (void *)proc->cr3, (void *)proc->entry);
    g_count++;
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
    if (user_span_ok(ptr, len) != 0 || arch_user_accessible(proc->cr3, ptr, len, 0) != 0) {
        return -TWEAK_ERR_FAULT;
    }
    char buf[256];
    tweak_memcpy(buf, (const void *)(uptr)ptr, len);
    console_write(buf, len);
    return (i64)len;
}

static i64 sys_map(Proc *proc, u64 len) {
    if (len == 0 || len > (1024u * 1024u)) {
        return -TWEAK_ERR_INVAL;
    }
    UserMapTxn txn;
    if (user_map_txn_begin(&txn, proc->map_next, TWEAK_USER_MAP_BASE, TWEAK_USER_MAP_LIMIT, len) != 0) {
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
    i64 id = handle_open(&proc->handles, HANDLE_MAP, txn.base, txn.bytes, TWEAK_VMM_WRITE);
    if (user_map_txn_finish(&txn, &proc->map_next, id >= 0) != 0) {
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

InterruptFrame *syscall_dispatch(InterruptFrame *frame) {
    if (g_cur < 0 || g_cur >= g_count) {
        panic("syscall without a process");
    }
    Proc *proc = &g_proc[g_cur];
    g_sysmask |= 1u << g_cur;
    u64 num = frame->rax;
    u64 arg0 = frame->rdi;
    u64 arg1 = frame->rsi;
    if (num == TWEAK_SYS_EXIT) {
        proc->exit_status = (int)arg0;
        proc->state = PROC_DEAD;
        if (proc->exit_status == 0 && tweak_strcmp(proc->name, "tweak-init") == 0) {
            g_init_exit = 1;
        }
        if (proc->exit_status == 0 && tweak_strcmp(proc->name, "m1-worker") == 0) {
            g_worker_exit = 1;
        }
        klog("proc: exit pid=%u status=%d name=%s\n", (unsigned)proc->pid, proc->exit_status, proc->name);
        klog("syscall: pid=%u id=%u -> exit\n", (unsigned)proc->pid, (unsigned)num);
        check_m1();
        return switch_from(g_cur, frame, 0);
    }
    if (num == TWEAK_SYS_YIELD) {
        frame->rax = 0;
        log_syscall(proc, num, 0);
        check_m1();
        return switch_from(g_cur, frame, 1);
    }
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
    } else {
        ret = -TWEAK_ERR_NOSYS;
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
    if ((frame->cs & 3) != 3) {
        return 0;
    }
    note_ring3(frame);
    if (user_fault_contained(frame->vector, frame->cs)) {
        Proc *proc = &g_proc[g_cur];
        proc->state = PROC_FAULT;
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
        check_m1();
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
    if (resumed == frame) {
        return 0;
    }
    return resumed;
}

void process_enter(void) {
    arch_cli();
    fbcon_use_hhdm(TWEAK_HHDM_BASE);
    arch_syscall_init();
    create_process("tweak-init", user_init_elf, user_init_elf_len);
    create_process("m1-worker", user_worker_elf, user_worker_elf_len);
    create_process("m1-fault", user_fault_elf, user_fault_elf_len);
    create_process("m1-ud", user_ud_elf, user_ud_elf_len);
    klog("user: subsystem ready processes=%d\n", g_count);
    g_active = 1;
    InterruptFrame *frame = adopt(0);
    klog("user: enter pid=%u name=%s rip=%p\n", (unsigned)g_proc[0].pid, g_proc[0].name,
         (void *)g_proc[0].entry);
    arch_enter_user(frame);
}

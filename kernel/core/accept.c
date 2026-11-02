#include "tweak/accept.h"

#include "tweak/arch.h"
#include "tweak/console.h"
#include "tweak/dev.h"
#include "tweak/device.h"
#include "tweak/heap.h"
#include "tweak/io.h"
#include "tweak/kproc.h"
#include "tweak/panic.h"
#include "tweak/pmm.h"
#include "tweak/string.h"

/* Acceptance harness. Frozen marker strings below are historical evidence
 * formats checked by scripts/qemu.sh and must not be reworded. */

extern const unsigned char user_init_elf[], user_worker_elf[], user_fault_elf[], user_ud_elf[];
extern const unsigned int user_init_elf_len, user_worker_elf_len, user_fault_elf_len, user_ud_elf_len;
extern const unsigned char user_m2_parent_elf[], user_m2_child_elf[], user_m2_hold_elf[];
extern const unsigned int user_m2_parent_elf_len, user_m2_child_elf_len, user_m2_hold_elf_len;
extern const unsigned char user_m3_parent_elf[], user_m3_sender_elf[], user_m3_hold_elf[];
extern const unsigned char user_m3_ro_elf[], user_m3_nx_elf[], user_m3_div_elf[], user_m3_fp_elf[];
extern const unsigned int user_m3_parent_elf_len, user_m3_sender_elf_len, user_m3_hold_elf_len;
extern const unsigned int user_m3_ro_elf_len, user_m3_nx_elf_len, user_m3_div_elf_len, user_m3_fp_elf_len;
extern const unsigned char user_m4_parent_elf[], user_m4_child_elf[], user_m4_mt_elf[], user_m4_exc_elf[];
extern const unsigned char user_m4_compat_elf[];
extern const unsigned int user_m4_parent_elf_len, user_m4_child_elf_len, user_m4_mt_elf_len, user_m4_exc_elf_len;
extern const unsigned int user_m4_compat_elf_len;
extern const unsigned char user_m5_main_elf[];
extern const unsigned int user_m5_main_elf_len;
extern const unsigned char user_m6_main_elf[], user_tsh_elf[];
extern const unsigned int user_m6_main_elf_len, user_tsh_elf_len;
extern const unsigned char user_m7_main_elf[];
extern const unsigned int user_m7_main_elf_len;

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
static int g_m1_done;
static int g_m2_done;
static int g_m3_done;
static int g_m3_exited;
static int g_m4_done;
static int g_m4_exited;
static int g_m5_done;
static int g_m5_exited;
static u64 g_m5_pages;
static int g_m6_done;
static int g_m7_done;
static int g_m7_exited;
static u64 g_m7_pages;
static int g_m6_exited;
static u64 g_m6_pages;
static int g_orphan_ok;
static u64 g_reuse_pid;
static int g_reuse_slot = -1;
static int g_new_work;
static unsigned g_ring3;
static unsigned g_sysmask;
static int g_sys_logs;
static int g_tick_logged;
static int g_exc_logs;
static u64 g_m4_pages;

static void check_m2(void);

#ifdef TWEAK_BOOT_SHELL
/* Shell boot (make shell): no acceptance chain. TweakShell runs on the
 * framebuffer and is started again if it exits. The image is linked in by
 * kernel/core/shell_image.S. */
extern const unsigned char tweak_shell_elf[], tweak_shell_elf_end[];
static u32 g_shell_starts;

static int shell_start(void) {
    u32 len = (u32)(tweak_shell_elf_end - tweak_shell_elf);
    if (g_shell_starts >= 8) {
        klog("shell: TweakShell keeps exiting; giving up\n");
        return -1;
    }
    g_shell_starts++;
    if (!proc_create("tweakshell", tweak_shell_elf, len, 0, -1)) {
        klog("shell: cannot start TweakShell (%u bytes)\n", (unsigned)len);
        return -1;
    }
    klog("shell: TweakShell started (%u bytes, start %u)\n", (unsigned)len, (unsigned)g_shell_starts);
    return 0;
}
#endif

int accept_verbose(void) {
#ifdef TWEAK_BOOT_SHELL
    return 0;
#else
    return !g_m3_done;
#endif
}

int accept_image(const char *name, const u8 **elf, u32 *len) {
    const struct {
        const char *name;
        const u8 *data;
        u32 size;
    } images[] = {
        {"m2-child", user_m2_child_elf, user_m2_child_elf_len},
        {"m2-hold", user_m2_hold_elf, user_m2_hold_elf_len},
        {"m3-sender", user_m3_sender_elf, user_m3_sender_elf_len},
        {"m3-hold", user_m3_hold_elf, user_m3_hold_elf_len},
        {"m3-ro", user_m3_ro_elf, user_m3_ro_elf_len},
        {"m3-nx", user_m3_nx_elf, user_m3_nx_elf_len},
        {"m3-div", user_m3_div_elf, user_m3_div_elf_len},
        {"m3-fp", user_m3_fp_elf, user_m3_fp_elf_len},
        {"m4-child", user_m4_child_elf, user_m4_child_elf_len},
        {"m4-mt", user_m4_mt_elf, user_m4_mt_elf_len},
        {"m4-exc", user_m4_exc_elf, user_m4_exc_elf_len},
        {"m4-compat", user_m4_compat_elf, user_m4_compat_elf_len},
        {"tsh", user_tsh_elf, user_tsh_elf_len},
    };
    for (u32 i = 0; i < sizeof(images) / sizeof(images[0]); i++) {
        if (!tweak_strcmp(name, images[i].name)) {
            *elf = images[i].data;
            *len = images[i].size;
            return 0;
        }
    }
    return -1;
}

int accept_boot(void) {
#ifdef TWEAK_BOOT_SHELL
    return shell_start();
#endif
    if (!proc_create("tweak-init", user_init_elf, user_init_elf_len, 0, -1) ||
        !proc_create("m1-worker", user_worker_elf, user_worker_elf_len, 0, -1) ||
        !proc_create("m1-fault", user_fault_elf, user_fault_elf_len, 0, -1) ||
        !proc_create("m1-ud", user_ud_elf, user_ud_elf_len, 0, -1) ||
        !proc_create("m2-parent", user_m2_parent_elf, user_m2_parent_elf_len, 0, -1)) {
        return -1;
    }
    return 0;
}

static unsigned popcount8(unsigned v) {
    unsigned n = 0;
    for (unsigned bit = 0; bit < PROC_CAP; bit++) {
        n += (v >> bit) & 1u;
    }
    return n;
}

static void check_m1(void) {
    if (g_m1_done) {
        return;
    }
    /* M1 evidence only. Later processes may still be running. */
    if (popcount8(g_ring3) < 2 || popcount8(g_sysmask) < 2 || g_preempts < 1) {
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
    if (!proc_create("m3-parent", user_m3_parent_elf, user_m3_parent_elf_len, 1, -1)) {
        panic("M3 acceptance process creation failed");
    }
    g_new_work = 1;
}

void accept_check(void) {
    check_m1();
    check_m2();
}

static int all_empty(void) {
    return proc_records_live() == 0 && thread_records_live() == 0;
}

int accept_idle(void) {
#ifdef TWEAK_BOOT_SHELL
    if (proc_records_live() == 0 && thread_records_live() == 0) {
        return shell_start() == 0;
    }
    return 0;
#endif
    g_new_work = 0;
    accept_check();
    if (g_new_work) {
        return 1;
    }
    if (all_empty() && g_m2_done && g_m3_exited && !g_leak && !g_m3_done) {
        g_m3_done = 1;
        klog("M3_OK TweakKernel 0.4.0-m3\n");
        g_m4_pages = pmm_free_pages() + heap_committed() / TWEAK_PAGE_SIZE;
        klog("m4: start free-pages=%u heap-pages=%u\n", (unsigned)pmm_free_pages(),
             (unsigned)(heap_committed() / TWEAK_PAGE_SIZE));
        if (!proc_create("m4-parent", user_m4_parent_elf, user_m4_parent_elf_len, 1, -1)) {
            panic("M4 acceptance process creation failed");
        }
        return 1;
    }
    if (g_m3_done && g_m4_exited && !g_m4_done) {
        u32 procs = proc_records_live();
        u32 threads = thread_records_live();
        u32 objs = sync_live_events() + sync_live_semaphores() + section_live_count() + port_live_count();
        u64 spages = section_live_pages();
        /* Physical pages are either free or kernel heap (which never shrinks;
         * thread kernel stacks grow it) plus at most the heap's own page
         * tables: one table page per 2 MiB of heap growth. */
        u64 now = pmm_free_pages() + heap_committed() / TWEAK_PAGE_SIZE;
        u64 slack = (heap_committed() >> 21) + 2;
        int pages_ok = now <= g_m4_pages && g_m4_pages - now <= slack;
        if (procs == 0 && threads == 0 && objs == 0 && spages == 0 && !g_leak && pages_ok) {
            g_m4_done = 1;
            klog("m4: accounting procs=0 threads=0 objects=0 section-pages=0 free-pages=%u heap-pages=%u\n",
                 (unsigned)pmm_free_pages(), (unsigned)(heap_committed() / TWEAK_PAGE_SIZE));
            klog("M4_OK TweakKernel 0.5.0-m4\n");
            g_m5_pages = pmm_free_pages() + heap_committed() / TWEAK_PAGE_SIZE;
            klog("m5: start free-pages=%u heap-pages=%u\n", (unsigned)pmm_free_pages(),
                 (unsigned)(heap_committed() / TWEAK_PAGE_SIZE));
            if (!proc_create("m5-main", user_m5_main_elf, user_m5_main_elf_len, 1, -1)) {
                panic("M5 acceptance process creation failed");
            }
            return 1;
        } else {
            klog("m4: FAIL accounting procs=%u threads=%u objects=%u section-pages=%u leak=%d pages=%u/%u\n", procs,
                 threads, objs, (unsigned)spages, g_leak, (unsigned)now, (unsigned)g_m4_pages);
        }
    }
    if (g_m4_done && g_m5_exited && !g_m5_done) {
        u32 procs = proc_records_live();
        u32 threads = thread_records_live();
        u32 objs = sync_live_events() + sync_live_semaphores() + sync_live_mutexes() + section_live_count() +
                   port_live_count() + file_live_count() + completion_live_count() + namespace_live();
        u64 spages = section_live_pages();
        u64 now = pmm_free_pages() + heap_committed() / TWEAK_PAGE_SIZE;
        u64 slack = (heap_committed() >> 21) + 2;
        int pages_ok = now <= g_m5_pages && g_m5_pages - now <= slack;
        if (procs == 0 && threads == 0 && objs == 0 && spages == 0 && !g_leak && pages_ok) {
            g_m5_done = 1;
            klog("m5: accounting procs=0 threads=0 objects=0 section-pages=0 free-pages=%u heap-pages=%u\n",
                 (unsigned)pmm_free_pages(), (unsigned)(heap_committed() / TWEAK_PAGE_SIZE));
            klog("M5_OK TweakKernel 0.6.0-m5\n");
            g_m6_pages = pmm_free_pages() + heap_committed() / TWEAK_PAGE_SIZE;
            klog("m6: start free-pages=%u heap-pages=%u\n", (unsigned)pmm_free_pages(),
                 (unsigned)(heap_committed() / TWEAK_PAGE_SIZE));
            if (!proc_create("m6-main", user_m6_main_elf, user_m6_main_elf_len, 1, -1)) {
                panic("M6 acceptance process creation failed");
            }
            return 1;
        } else {
            klog("m5: FAIL accounting procs=%u threads=%u objects=%u section-pages=%u leak=%d pages=%u/%u\n", procs,
                 threads, objs, (unsigned)spages, g_leak, (unsigned)now, (unsigned)g_m5_pages);
        }
    }
    if (g_m5_done && g_m6_exited && !g_m6_done) {
        u32 procs = proc_records_live();
        u32 threads = thread_records_live();
        u32 objs = sync_live_events() + sync_live_semaphores() + sync_live_mutexes() + section_live_count() +
                   port_live_count() + file_live_count() + completion_live_count() + namespace_live() +
                   term_live_count() + (u32)fbdev_owned() + (u32)input_owned();
        u64 now = pmm_free_pages() + heap_committed() / TWEAK_PAGE_SIZE;
        u64 slack = (heap_committed() >> 21) + 2;
        int pages_ok = now <= g_m6_pages && g_m6_pages - now <= slack;
        if (procs == 0 && threads == 0 && objs == 0 && !g_leak && pages_ok) {
            g_m6_done = 1;
            klog("m6: accounting procs=0 threads=0 objects=0 devices=released free-pages=%u heap-pages=%u\n",
                 (unsigned)pmm_free_pages(), (unsigned)(heap_committed() / TWEAK_PAGE_SIZE));
            klog("M6_OK TweakKernel 0.7.0-m6\n");
            g_m7_pages = pmm_free_pages() + heap_committed() / TWEAK_PAGE_SIZE;
            klog("m7: start free-pages=%u heap-pages=%u\n", (unsigned)pmm_free_pages(),
                 (unsigned)(heap_committed() / TWEAK_PAGE_SIZE));
            if (!proc_create("m7-main", user_m7_main_elf, user_m7_main_elf_len, 1, -1)) {
                panic("M7 acceptance process creation failed");
            }
            return 1;
        } else {
            klog("m6: FAIL accounting procs=%u threads=%u objects=%u leak=%d pages=%u/%u\n", procs, threads, objs,
                 g_leak, (unsigned)now, (unsigned)g_m6_pages);
        }
    }
    if (g_m6_done && g_m7_exited && !g_m7_done) {
        u32 procs = proc_records_live();
        u32 threads = thread_records_live();
        u32 objs = sync_live_events() + sync_live_semaphores() + sync_live_mutexes() + section_live_count() +
                   port_live_count() + file_live_count() + completion_live_count() + namespace_live() +
                   term_live_count() + (u32)fbdev_owned() + (u32)input_owned();
        u32 devs = device_live_count();
        u64 now = pmm_free_pages() + heap_committed() / TWEAK_PAGE_SIZE;
        /* Register windows mapped for the first time (MSI-X table) keep
         * their kernel page tables: allow a few pages for them. */
        u64 slack = (heap_committed() >> 21) + 6;
        int pages_ok = now <= g_m7_pages && g_m7_pages - now <= slack;
        if (procs == 0 && threads == 0 && objs == 0 && devs == 0 && !g_leak && pages_ok) {
            g_m7_done = 1;
            klog("m7: accounting procs=0 threads=0 objects=0 devices=0 vectors=0 dma=0 free-pages=%u heap-pages=%u\n",
                 (unsigned)pmm_free_pages(), (unsigned)(heap_committed() / TWEAK_PAGE_SIZE));
            klog("M7_OK TweakKernel 0.8.0-m7\n");
        } else {
            klog("m7: FAIL accounting procs=%u threads=%u objects=%u devices=%u leak=%d pages=%u/%u\n", procs,
                 threads, objs, devs, g_leak, (unsigned)now, (unsigned)g_m7_pages);
        }
    }
    if (!g_m7_done) {
        klog("acceptance: incomplete, no runnable process\n");
    }
    return 0;
}

static void reuse_orphan_slot(int slot) {
    Process *p = proc_slot(slot);
    if (!p || p->state != PSTATE_FREE || p->obj.refs != 0) {
        klog("orphan: slot busy %d\n", slot);
        return;
    }
    Process *neu = proc_create("m2-reuse", user_m2_child_elf, user_m2_child_elf_len, 1, slot);
    if (neu != p) {
        klog("orphan: reuse failed slot=%d\n", slot);
        return;
    }
    g_reuse_pid = neu->pid;
    klog("orphan: reused slot=%d pid=%u\n", slot, (unsigned)g_reuse_pid);
}

void accept_poll(void) {
    if (g_reuse_slot >= 0) {
        int slot = g_reuse_slot;
        g_reuse_slot = -1;
        reuse_orphan_slot(slot);
    }
}

void accept_proc_freed(int slot, u64 pid, const char *name, int orphaned) {
    if (orphaned && tweak_strcmp(name, "m2-hold") == 0 && !g_reuse_pid) {
        klog("orphan: exited pid=%u slot=%d\n", (unsigned)pid, slot);
        g_reuse_slot = slot;
        return;
    }
    if (g_reuse_pid != 0 && pid == g_reuse_pid && !g_leak) {
        g_orphan_ok = 1;
        klog("orphan: reaped pid=%u slot=%d\n", (unsigned)pid, slot);
    }
}

void accept_ring3(const Process *p, int slot, const InterruptFrame *frame) {
    if (slot < 0 || slot >= PROC_CAP) {
        return;
    }
    unsigned bit = 1u << slot;
    if (g_ring3 & bit) {
        return;
    }
    g_ring3 |= bit;
    klog("user: ring3 pid=%u cs=%x rip=%p\n", (unsigned)p->pid, (unsigned)frame->cs, (void *)frame->rip);
}

void accept_syscall_enter(int slot) {
    if (slot >= 0 && slot < PROC_CAP) {
        g_sysmask |= 1u << slot;
    }
}

void accept_syscall_result(const Process *p, u64 num, i64 ret) {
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
    if (!p->verbose) {
        return;
    }
    if (num == TWEAK_SYS_TICKS) {
        if (!g_tick_logged) {
            g_tick_logged = 1;
            klog("syscall: pid=%u id=%u -> ticks\n", (unsigned)p->pid, (unsigned)num);
        }
        return;
    }
    if (num == TWEAK_SYS_SPAWN || num == TWEAK_SYS_WAIT || num == TWEAK_SYS_SLEEP) {
        klog("syscall: pid=%u id=%u -> %d\n", (unsigned)p->pid, (unsigned)num, (int)ret);
        return;
    }
    if (g_sys_logs >= 12 && ret >= 0) {
        return;
    }
    if (ret >= 0) {
        g_sys_logs++;
    }
    klog("syscall: pid=%u id=%u -> %d\n", (unsigned)p->pid, (unsigned)num, (int)ret);
}

void accept_preempt(u64 pid, u64 next_pid, u64 rip) {
    if (g_preempts < 4) {
        klog("sched: preempt pid=%u -> pid=%u rip=%p\n", (unsigned)pid, (unsigned)next_pid, (void *)rip);
    }
    g_preempts++;
}

void accept_exit_call(const Process *p, u64 num, i64 status) {
    if (status == 0 && !tweak_strcmp(p->name, "m3-parent")) {
        g_m3_exited = 1;
    }
    if (status == 0 && !tweak_strcmp(p->name, "m4-parent")) {
        g_m4_exited = 1;
    }
    if (status == 0 && !tweak_strcmp(p->name, "m5-main")) {
        g_m5_exited = 1;
    }
    if (status == 0 && !tweak_strcmp(p->name, "m6-main")) {
        g_m6_exited = 1;
    }
    if (status == 0 && !tweak_strcmp(p->name, "m7-main")) {
        g_m7_exited = 1;
    }
    if (status == 0 && tweak_strcmp(p->name, "tweak-init") == 0) {
        g_init_exit = 1;
    }
    if (status == 0 && tweak_strcmp(p->name, "m1-worker") == 0) {
        g_worker_exit = 1;
    }
    if (status == 0 && tweak_strcmp(p->name, "m2-parent") == 0) {
        g_parent_exit = 1;
    }
    klog("proc: exit pid=%u status=%d name=%s\n", (unsigned)p->pid, (int)status, p->name);
    klog("syscall: pid=%u id=%u -> exit\n", (unsigned)p->pid, (unsigned)num);
}

void accept_fault(const Process *p, const InterruptFrame *frame) {
    if (frame->vector == 14) {
        g_pf = 1;
        klog("proc: fault pid=%u vec=%u cr2=%p rip=%p name=%s\n", (unsigned)p->pid, (unsigned)frame->vector,
             (void *)arch_read_cr2(), (void *)frame->rip, p->name);
        return;
    }
    if (frame->vector == 6) {
        g_ud = 1;
    }
    klog("proc: fault pid=%u vec=%u rip=%p name=%s\n", (unsigned)p->pid, (unsigned)frame->vector,
         (void *)frame->rip, p->name);
}

void accept_exception(const Process *p, u64 vector) {
    if (g_exc_logs < 8) {
        g_exc_logs++;
        klog("exc: deliver pid=%u vec=%u\n", (unsigned)p->pid, (unsigned)vector);
    }
}

void accept_reap(const Process *p, u32 held, u32 freed) {
    if (freed != held) {
        g_leak = 1;
        klog("reap: leak pid=%u held=%u freed=%u\n", (unsigned)p->pid, held, freed);
        return;
    }
    if (!p->spawned) {
        return;
    }
    g_balanced++;
    klog("reap: pid=%u held=%u freed=%u\n", (unsigned)p->pid, held, freed);
    if (g_balanced == 4 && !g_leak) {
        klog("reap: balanced\n");
    }
}

void accept_wait_status(const char *name, i64 status) {
    if (status == 42 && tweak_strcmp(name, "m2-child") == 0) {
        g_wait_ok = 1;
    }
}

void accept_slept(const Process *p, u64 ticks) {
    if (ticks > 0 && tweak_strcmp(p->name, "m2-parent") == 0) {
        g_slept = 1;
    }
}

void accept_ipc(const Process *p, const u8 *bytes, u32 len) {
    if (len == 4 && bytes[0] == 'p' && bytes[1] == 'i' && bytes[2] == 'n' && bytes[3] == 'g') {
        g_ipc_ok = 1;
        klog("ipc: recv pid=%u len=4\n", (unsigned)p->pid);
    }
}

void accept_anon_unmapped(const Process *p) {
    if (tweak_strcmp(p->name, "m2-parent") == 0) {
        g_anon_ok = 1;
    }
}

void accept_perm_denied(void) {
    g_perm_ok = 1;
}

void accept_spawn_rejected(void) {
    g_spawn_reject = 1;
}

int accept_page_leak(void) {
    return g_leak;
}

/* Hardware seams for the M4 host harness. The production lifecycle, wait,
 * object, VM, paging, copy and syscall code is linked unchanged; only the
 * functions below (CPU registers, MSRs, FPU, timer, console, physical
 * memory) are replaced at link time. */
#include "kstubs.h"

#include "tweak/arch.h"
#include "tweak/frame.h"
#include "tweak/string.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---------------------------------------------------- physical memory */

static u8 (*g_ram)[4096];
static u8 g_used[SIM_PAGES];
long sim_budget = -1;
long sim_live;
u64 sim_cr2;
u64 sim_ticks;
u8 sim_fpu[ARCH_FPU_BYTES];
u64 sim_fs, sim_kgs;
int sim_quiet = 1;
jmp_buf *sim_halt_jmp;
long sim_idle_spins;

static u64 g_cr3;

u64 pmm_alloc(void) {
    if (sim_budget == 0) {
        return 0;
    }
    if (!g_ram) {
        g_ram = aligned_alloc(4096, (size_t)SIM_PAGES * 4096);
        if (!g_ram) abort();
    }
    for (int i = 1; i < SIM_PAGES; i++) {
        if (!g_used[i]) {
            g_used[i] = 1;
            sim_live++;
            if (sim_budget > 0) sim_budget--;
            memset(g_ram[i], 0xCD, 4096); /* stale contents must never be observed */
            return (u64)i * 4096;
        }
    }
    return 0;
}

u64 pmm_alloc_any(void) { return pmm_alloc(); }

u64 pmm_alloc_contig(u64 n) {
    if (sim_budget == 0 || n == 0) {
        return 0;
    }
    if (!g_ram) {
        g_ram = aligned_alloc(4096, (size_t)SIM_PAGES * 4096);
        if (!g_ram) abort();
    }
    u64 run = 0;
    for (u64 i = 1; i < SIM_PAGES; i++) {
        run = g_used[i] ? 0 : run + 1;
        if (run == n) {
            for (u64 k = i + 1 - n; k <= i; k++) {
                g_used[k] = 1;
                sim_live++;
                memset(g_ram[k], 0xCD, 4096);
            }
            if (sim_budget > 0) sim_budget = sim_budget > (long)n ? sim_budget - (long)n : 0;
            return (i + 1 - n) * 4096;
        }
    }
    return 0;
}

void pmm_free(u64 phys) {
    if (!phys || phys % 4096 || phys / 4096 >= SIM_PAGES || !g_used[phys / 4096]) {
        fprintf(stderr, "sim: bad or double pmm_free %llx\n", (unsigned long long)phys);
        abort();
    }
    g_used[phys / 4096] = 0;
    sim_live--;
}

u64 pmm_free_pages(void) {
    u64 free = (u64)(SIM_PAGES - 1 - sim_live);
    /* A budget models the frames left: commit charges check against it. */
    return sim_budget >= 0 && (u64)sim_budget < free ? (u64)sim_budget : free;
}

u64 pmm_usable_pages(void) {
    return (u64)(SIM_PAGES - 1);
}

/* The boot report's hardware facts (no CPU or USB in the simulation). */
void arch_cpu_brand(char out[49]) {
    snprintf(out, 49, "host simulation");
}

void input_driver_counters(void *info) {
    (void)info; /* no drivers in the simulation */
}

void xhci_counts(u32 *devices, u32 *keyboards, u32 *mice, u32 *hubs) {
    *devices = *keyboards = *mice = *hubs = 0;
}

void *arch_page_pointer(u64 phys, int hhdm) {
    (void)hhdm;
    if (phys / 4096 >= SIM_PAGES || !g_used[phys / 4096]) {
        fprintf(stderr, "sim: access to unowned frame %llx\n", (unsigned long long)phys);
        abort();
    }
    return g_ram[phys / 4096] + phys % 4096;
}

void arch_invalidate_page(u64 virt) { (void)virt; }
u64 arch_read_cr3(void) { return g_cr3; }
void arch_load_cr3(u64 phys) { g_cr3 = phys & ~0xFFFULL; }
u64 arch_read_cr2(void) { return sim_cr2; }
u64 arch_read_cr0(void) { return 0; }
u64 arch_read_cr4(void) { return 0; }

/* ------------------------------------------------------- CPU state */

void arch_set_user_kernel_stack(u64 top) { (void)top; }
void arch_syscall_init(void) {}
void arch_enter_user(struct InterruptFrame *frame) {
    (void)frame;
    abort();
}
void arch_cli(void) {}
void arch_reset(void) {
    fprintf(stderr, "sim: reset\n");
    abort();
}
void arch_sti(void) {}
void uart_flush(void) {}

void arch_halt(void) {
    if (sim_halt_jmp) {
        longjmp(*sim_halt_jmp, 1);
    }
    fprintf(stderr, "sim: kernel halted outside an expected halt\n");
    abort();
}

/* Idle with interrupts enabled: one timer tick arrives. */
void arch_idle_wait(void) {
    sim_ticks++;
    if (++sim_idle_spins > 100000) {
        fprintf(stderr, "sim: idle loop never woke a thread (deadlock)\n");
        abort();
    }
}

int arch_fpu_init(void) { return 0; }
void arch_fpu_save(void *area) { memcpy(area, sim_fpu, ARCH_FPU_BYTES); }
void arch_fpu_restore(const void *area) { memcpy(sim_fpu, area, ARCH_FPU_BYTES); }
void arch_tls_load(u64 fs, u64 gs) {
    sim_fs = fs;
    sim_kgs = gs;
}
void arch_tls_save(u64 *fs, u64 *gs) {
    *fs = sim_fs;
    *gs = sim_kgs;
}

u32 g_fpu_mxcsr_mask = 0xFFBFu;
u64 sim_xfeatures = 3;
/* Simulated AVX upper halves kept at a fixed offset in the save area. */
#define SIM_AVX_OFF 576
u64 arch_fpu_xfeatures(void) { return sim_xfeatures; }
/* Simulated AVX upper halves live in a fixed spot of the host save area
 * image (the real kernel uses the CPUID-reported XSAVE offset). */
void arch_fpu_get_ymm_hi(const void *area, u8 *out256) {
    if (sim_xfeatures & 4) memcpy(out256, (const u8 *)area + SIM_AVX_OFF, 256);
    else memset(out256, 0, 256);
}
void arch_fpu_set_ymm_hi(void *area, const u8 *in256) {
    if (sim_xfeatures & 4) memcpy((u8 *)area + SIM_AVX_OFF, in256, 256);
}

u32 tweak_cpu_count(void) { return 1; }

u64 timer_ticks(void) { return sim_ticks; }
u64 timer_now_ns(void) { return sim_ticks * 10000000ull; }

void fbcon_use_hhdm(u64 hhdm) { (void)hhdm; }
void fbcon_suspend(int on) {
    (void)on;
}


void console_write(const char *s, u64 n) {
    if (!sim_quiet) fwrite(s, 1, n, stdout);
}

void klog_segments(u64 cap, const char **a, u64 *na, const char **b, u64 *nb) {
    static const char text[] = "kstubs: log\n";
    u64 n = cap < sizeof(text) - 1 ? cap : sizeof(text) - 1;
    *a = text + sizeof(text) - 1 - n;
    *na = n;
    *b = text;
    *nb = 0;
}

void klog(const char *fmt, ...) {
    if (sim_quiet) return;
    va_list ap;
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
}

int sim_frame_used(u64 phys) {
    return phys / 4096 < SIM_PAGES && g_used[phys / 4096];
}

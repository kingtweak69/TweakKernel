#pragma once

#include "tweak/spinlock.h"
#include "tweak/types.h"

/* Per-CPU state (M5 design; one CPU today).
 *
 * These fields are per-CPU under SMP and are currently kernel globals in
 * process.c and cpu.c: the running thread (g_cur), its kernel RSP (the TSS
 * RSP0 and g_arch_gs.kernel_rsp), the live FP/TLS owner (g_hw_owner), and the
 * deferred-kstack list. M6 AP bring-up turns each into a PerCpu entry indexed
 * by LAPIC id, gives each CPU its own GS block (so SWAPGS reaches per-CPU
 * data), its own TSS and double-fault stack, and either its own run queue or
 * a shared run queue under the scheduler lock. No AP is started in M5; the
 * kernel asserts a single CPU.
 */
#define TWEAK_NR_CPUS 8

typedef struct PerCpu {
    u32 id;             /* LAPIC id (0 for the boot CPU) */
    u32 online;
    int cur_thread;     /* index into the thread table, or -1 */
    u64 kernel_rsp;     /* TSS RSP0 for this CPU */
    void *hw_fp_owner;  /* Thread* that owns the live FP/TLS registers here */
    void *gs_block;     /* this CPU's ArchGs (SWAPGS target) */
    TweakSpinlock reserved;
} PerCpu;

/* 1 until M6 AP bring-up. */
u32 tweak_cpu_count(void);

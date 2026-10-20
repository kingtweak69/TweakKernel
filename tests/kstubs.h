#pragma once
#include "tweak/arch.h"
#include "tweak/types.h"
#include <setjmp.h>

#define SIM_PAGES 16384 /* 64 MiB of simulated physical memory */

extern long sim_budget;     /* successful pmm_alloc calls left; -1 = unlimited */
extern long sim_live;       /* frames currently allocated */
extern u64 sim_cr2;
extern u64 sim_ticks;
extern u8 sim_fpu[ARCH_FPU_BYTES]; /* simulated live x87/SSE(/AVX) register file */
extern u64 sim_fs, sim_kgs; /* FS_BASE and the inactive (user) GS base */
extern int sim_quiet;
extern u64 sim_xfeatures; /* simulated enabled XSAVE components (TWEAK_XSTATE_*) */
extern jmp_buf *sim_halt_jmp;
extern long sim_idle_spins;
extern int sim_fbcon_suspended;
int sim_frame_used(u64 phys);

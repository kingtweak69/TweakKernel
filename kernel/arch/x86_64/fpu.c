#include "tweak/arch.h"

/* Per-thread x87/SSE ownership (M4).
 *
 * Policy: eager switch. When the scheduler adopts a different thread, the
 * outgoing live thread is saved with FXSAVE64 and the incoming one restored
 * with FXRSTOR64. Only x87 + SSE (the x86_64 baseline) are enabled:
 * CR4.OSXSAVE is cleared so AVX/XSAVE state cannot exist, CR4.FSGSBASE is
 * cleared so user FS/GS bases change only through the kernel (or a selector
 * load, which the kernel reads back), and CR4.PKE is cleared so PKRU cannot
 * become unsaved per-thread state. XSAVE would be required before AVX.
 */

static u64 rdmsr(u32 msr) {
    u32 lo;
    u32 hi;
    __asm__ volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
    return ((u64)hi << 32) | lo;
}

static void wrmsr(u32 msr, u64 value) {
    __asm__ volatile("wrmsr" ::"a"((u32)value), "d"((u32)(value >> 32)), "c"(msr));
}

#define MSR_FS_BASE 0xC0000100u
#define MSR_KERNEL_GS_BASE 0xC0000102u

int arch_fpu_init(void) {
    u32 a, b, c, d;
    __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(1), "c"(0));
    const u32 need = (1u << 0) | (1u << 24) | (1u << 25) | (1u << 26); /* FPU FXSR SSE SSE2 */
    if ((d & need) != need) {
        return -1;
    }
    u64 cr0 = arch_read_cr0();
    cr0 &= ~((1ULL << 2) | (1ULL << 3)); /* EM, TS */
    cr0 |= (1ULL << 1) | (1ULL << 5);    /* MP, NE: #MF instead of IRQ13 */
    __asm__ volatile("mov %0, %%cr0" ::"r"(cr0) : "memory");
    u64 cr4 = arch_read_cr4();
    cr4 |= (1ULL << 9) | (1ULL << 10);                    /* OSFXSR, OSXMMEXCPT */
    cr4 &= ~((1ULL << 16) | (1ULL << 18) | (1ULL << 22)); /* FSGSBASE, OSXSAVE, PKE */
    __asm__ volatile("mov %0, %%cr4" ::"r"(cr4) : "memory");
    __asm__ volatile("fninit" ::: "memory");
    /* MXCSR_MASK: the bits FXRSTOR accepts (0 means the legacy 0xFFBF). */
    static u8 probe[512] TWEAK_ALIGN(16);
    __asm__ volatile("fxsave64 (%0)" ::"r"(probe) : "memory");
    u32 mask = (u32)probe[28] | ((u32)probe[29] << 8) | ((u32)probe[30] << 16) | ((u32)probe[31] << 24);
    g_fpu_mxcsr_mask = mask ? mask : 0xFFBFu;
    return 0;
}

/* FXSAVE only until XSAVE support (M5 phase 6): no AVX state exists. */
u64 arch_fpu_xfeatures(void) {
    return 3;
}

void arch_fpu_get_ymm_hi(const void *area, u8 *out256) {
    (void)area;
    for (int i = 0; i < 256; i++) {
        out256[i] = 0;
    }
}

void arch_fpu_set_ymm_hi(void *area, const u8 *in256) {
    (void)area;
    (void)in256;
}

void arch_fpu_save(void *area) {
    __asm__ volatile("fxsave64 (%0)" ::"r"(area) : "memory");
}

/* AMD FXRSTOR leaves FIP/FDP/FOP unchanged unless an exception is pending,
 * which would expose the previous thread's x87 pointers. Clearing exceptions,
 * emptying the tag word and loading a kernel constant first overwrites them
 * with a fixed value on every vendor before the real restore. */
static const u32 g_fpu_scrub = 0;

void arch_fpu_restore(const void *area) {
    __asm__ volatile("fnclex\n\temms\n\tfildl %0" ::"m"(g_fpu_scrub) : "memory");
    __asm__ volatile("fxrstor64 (%0)" ::"r"(area) : "memory");
}

void arch_tls_load(u64 fs_base, u64 gs_base) {
    wrmsr(MSR_FS_BASE, fs_base);
    wrmsr(MSR_KERNEL_GS_BASE, gs_base);
}

void arch_tls_save(u64 *fs_base, u64 *gs_base) {
    *fs_base = rdmsr(MSR_FS_BASE);
    *gs_base = rdmsr(MSR_KERNEL_GS_BASE);
}

#include "tweak/arch.h"
#include "tweak/console.h"
#include "tweak/syscall.h"

/* Per-thread x87/SSE(/AVX) ownership (M4, extended in M5).
 *
 * Policy: eager switch. When the scheduler adopts a different thread, the
 * outgoing live thread is saved and the incoming one restored. The save
 * area holds either an FXSAVE image (x87+SSE) or, when the CPU has XSAVE,
 * an XSAVE image whose XCR0 is x87+SSE and, only when the CPU also has AVX,
 * AVX. AVX is enabled when the hardware supports it, never merely because
 * CPUID advertises a component: OSXSAVE and XCR0 are configured explicitly
 * and XCR0 is confined to the components this kernel manages.
 *
 * CR4.FSGSBASE and CR4.PKE stay clear (FS/GS bases change only through the
 * kernel; no unsaved PKRU). Without XSAVE the kernel runs exactly the M4
 * FXSAVE path.
 */

static int g_xsave;        /* XSAVE/XRSTOR in use */
static u64 g_xcr0;         /* components managed (bit0 x87, bit1 SSE, bit2 AVX) */
static u32 g_area_size;    /* bytes the CPU writes for g_xcr0 */
static u32 g_avx_off;      /* offset of the AVX (YMM_hi) component in the area */

u32 g_fpu_mxcsr_mask = 0xFFBFu;

static u64 rdmsr(u32 msr) {
    u32 lo, hi;
    __asm__ volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
    return ((u64)hi << 32) | lo;
}
static void wrmsr(u32 msr, u64 value) {
    __asm__ volatile("wrmsr" ::"a"((u32)value), "d"((u32)(value >> 32)), "c"(msr));
}
static void cpuid(u32 leaf, u32 sub, u32 *a, u32 *b, u32 *c, u32 *d) {
    __asm__ volatile("cpuid" : "=a"(*a), "=b"(*b), "=c"(*c), "=d"(*d) : "a"(leaf), "c"(sub));
}

void arch_cpu_brand(char out[49]) {
    u32 a, b, c, d;
    cpuid(0x80000000u, 0, &a, &b, &c, &d);
    if (a < 0x80000004u) {
        const char *s = "unknown CPU";
        int i = 0;
        for (; s[i]; i++) out[i] = s[i];
        out[i] = 0;
        return;
    }
    u32 *w = (u32 *)(void *)out;
    for (u32 leaf = 0; leaf < 3; leaf++) {
        cpuid(0x80000002u + leaf, 0, &w[leaf * 4], &w[leaf * 4 + 1], &w[leaf * 4 + 2], &w[leaf * 4 + 3]);
    }
    out[48] = 0;
    /* Brand strings are often padded with leading spaces. */
    int lead = 0;
    while (out[lead] == ' ') lead++;
    int i = 0;
    for (; out[lead + i]; i++) out[i] = out[lead + i];
    out[i] = 0;
}

#define MSR_FS_BASE 0xC0000100u
#define MSR_KERNEL_GS_BASE 0xC0000102u

static void xsetbv(u32 reg, u64 value) {
    __asm__ volatile("xsetbv" ::"c"(reg), "a"((u32)value), "d"((u32)(value >> 32)));
}

int arch_fpu_init(void) {
    u32 a, b, c, d;
    cpuid(1, 0, &a, &b, &c, &d);
    const u32 need = (1u << 0) | (1u << 24) | (1u << 25) | (1u << 26); /* FPU FXSR SSE SSE2 */
    if ((d & need) != need) {
        return -1;
    }
    u64 cr0 = arch_read_cr0();
    cr0 &= ~((1ULL << 2) | (1ULL << 3)); /* EM, TS */
    cr0 |= (1ULL << 1) | (1ULL << 5);    /* MP, NE */
    __asm__ volatile("mov %0, %%cr0" ::"r"(cr0) : "memory");
    u64 cr4 = arch_read_cr4();
    cr4 |= (1ULL << 9) | (1ULL << 10);        /* OSFXSR, OSXMMEXCPT */
    cr4 &= ~((1ULL << 16) | (1ULL << 22));    /* FSGSBASE, PKE */

    int has_xsave = (c >> 26) & 1;
    int has_avx = (c >> 28) & 1;
    g_xsave = 0;
    g_xcr0 = 0;
    if (has_xsave) {
        cr4 |= (1ULL << 18); /* OSXSAVE: enables XSETBV and advertises it to user CPUID */
        __asm__ volatile("mov %0, %%cr4" ::"r"(cr4) : "memory");
        /* XCR0: x87 (mandatory) + SSE, + AVX only if the CPU supports it and
         * leaf 0xD reports SSE and (optionally) AVX available. */
        u32 xa, xb, xc, xd;
        cpuid(0x0D, 0, &xa, &xb, &xc, &xd);
        u64 supported = ((u64)xd << 32) | xa;
        u64 want = 1ULL; /* x87 */
        if (supported & 2ULL) {
            want |= 2ULL; /* SSE */
        }
        if (has_avx && (supported & 4ULL)) {
            want |= 4ULL; /* AVX */
        }
        xsetbv(0, want);
        g_xcr0 = want;
        cpuid(0x0D, 0, &xa, &xb, &xc, &xd);
        g_area_size = xb; /* size for the current XCR0 */
        if (g_area_size && g_area_size <= ARCH_FPU_BYTES) {
            g_xsave = 1;
            if (want & 4ULL) {
                cpuid(0x0D, 2, &xa, &xb, &xc, &xd); /* AVX component */
                g_avx_off = xb;
                if (g_avx_off + 256 > ARCH_FPU_BYTES) {
                    g_avx_off = 0;
                }
            }
        } else {
            /* Area larger than our per-thread slot: stay on FXSAVE. */
            cr4 &= ~(1ULL << 18);
            __asm__ volatile("mov %0, %%cr4" ::"r"(cr4) : "memory");
            g_xcr0 = 0;
        }
    } else {
        cr4 &= ~(1ULL << 18); /* OSXSAVE off without XSAVE */
        __asm__ volatile("mov %0, %%cr4" ::"r"(cr4) : "memory");
    }

    __asm__ volatile("fninit" ::: "memory");
    u8 probe[512] __attribute__((aligned(16)));
    __asm__ volatile("fxsave64 (%0)" ::"r"(probe) : "memory");
    u32 mask = (u32)probe[28] | ((u32)probe[29] << 8) | ((u32)probe[30] << 16) | ((u32)probe[31] << 24);
    g_fpu_mxcsr_mask = mask ? mask : 0xFFBFu;

    klog("fpu: %s area=%u xcr0=%llx avx=%s\n", g_xsave ? "xsave" : "fxsave", (unsigned)(g_xsave ? g_area_size : 512),
         (unsigned long long)g_xcr0, (g_xcr0 & 4) ? "on" : "off");
    return 0;
}

u64 arch_fpu_xfeatures(void) {
    if (!g_xsave) {
        return TWEAK_XSTATE_X87 | TWEAK_XSTATE_SSE;
    }
    u64 f = 0;
    if (g_xcr0 & 1) f |= TWEAK_XSTATE_X87;
    if (g_xcr0 & 2) f |= TWEAK_XSTATE_SSE;
    if (g_xcr0 & 4) f |= TWEAK_XSTATE_AVX;
    return f;
}

void arch_fpu_get_ymm_hi(const void *area, u8 *out256) {
    if (g_avx_off) {
        const u8 *a = (const u8 *)area;
        for (int i = 0; i < 256; i++) out256[i] = a[g_avx_off + i];
    } else {
        for (int i = 0; i < 256; i++) out256[i] = 0;
    }
}

void arch_fpu_set_ymm_hi(void *area, const u8 *in256) {
    if (g_avx_off) {
        u8 *a = (u8 *)area;
        for (int i = 0; i < 256; i++) a[g_avx_off + i] = in256[i];
        /* Mark the AVX component present so XRSTOR loads it. */
        u64 bv;
        __builtin_memcpy(&bv, a + 512, sizeof(bv));
        bv |= 4ULL;
        __builtin_memcpy(a + 512, &bv, sizeof(bv));
    }
}

void arch_fpu_save(void *area) {
    if (g_xsave) {
        u32 lo = (u32)g_xcr0, hi = (u32)(g_xcr0 >> 32);
        __asm__ volatile("xsave64 (%0)" ::"r"(area), "a"(lo), "d"(hi) : "memory");
    } else {
        __asm__ volatile("fxsave64 (%0)" ::"r"(area) : "memory");
    }
}

/* AMD FXRSTOR/XRSTOR leave FIP/FDP/FOP unchanged unless an exception is
 * pending, which would expose the previous thread's x87 pointers. Clearing
 * exceptions, emptying the tag word and loading a kernel constant first
 * overwrites them with a fixed value on every vendor before the real
 * restore. */
static const u32 g_fpu_scrub = 0;

void arch_fpu_restore(const void *area) {
    __asm__ volatile("fnclex\n\temms\n\tfildl %0" ::"m"(g_fpu_scrub) : "memory");
    if (g_xsave) {
        u32 lo = (u32)g_xcr0, hi = (u32)(g_xcr0 >> 32);
        __asm__ volatile("xrstor64 (%0)" ::"r"(area), "a"(lo), "d"(hi) : "memory");
    } else {
        __asm__ volatile("fxrstor64 (%0)" ::"r"(area) : "memory");
    }
}

void arch_tls_load(u64 fs_base, u64 gs_base) {
    wrmsr(MSR_FS_BASE, fs_base);
    wrmsr(MSR_KERNEL_GS_BASE, gs_base);
}
void arch_tls_save(u64 *fs_base, u64 *gs_base) {
    *fs_base = rdmsr(MSR_FS_BASE);
    *gs_base = rdmsr(MSR_KERNEL_GS_BASE);
}

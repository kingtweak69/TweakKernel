#include "tweak/arch.h"
#include "tweak/string.h"
#include "tweak/syscall.h"

/* FP/SIMD image import/export for THREAD_GET/SET_CONTEXT (M5).
 *
 * Pure data handling, no FP instructions: linked into the kernel and into
 * the host harness unchanged. The rule for SET is that the kernel never
 * loads a user-built image it has not proven the restore instruction will
 * accept: FXRSTOR/XRSTOR #GP in ring 0 on reserved MXCSR bits, which would
 * be a user-triggerable kernel fault. The XSAVE header is never taken from
 * user space; it is rebuilt by the kernel. */

/* MXCSR bits the CPU accepts (FXSAVE's MXCSR_MASK, 0xFFBF when it reports 0). */
u32 g_fpu_mxcsr_mask = 0xFFBFu;

int arch_fpu_import(void *area, const u8 *fxsave, const u8 *ymm_hi) {
    if (ymm_hi && !(arch_fpu_xfeatures() & TWEAK_XSTATE_AVX)) {
        return -1;
    }
    if (fxsave) {
        u32 mxcsr;
        tweak_memcpy(&mxcsr, fxsave + 24, sizeof(mxcsr));
        if (mxcsr & ~g_fpu_mxcsr_mask) {
            return -1;
        }
    }
    if (fxsave) {
        u8 *a = (u8 *)area;
        /* Bytes 0..415 are architectural state; 416..511 are reserved or
         * software-available and are kept as the kernel had them. The
         * MXCSR_MASK field (28..31) is informational on restore. */
        tweak_memcpy(a, fxsave, 416);
        u32 mask = g_fpu_mxcsr_mask;
        tweak_memcpy(a + 28, &mask, sizeof(mask));
    }
    if (ymm_hi) {
        arch_fpu_set_ymm_hi(area, ymm_hi);
    }
    return 0;
}

void arch_fpu_export(const void *area, u8 *fxsave, u8 *ymm_hi, u64 *mask) {
    tweak_memcpy(fxsave, area, 512);
    tweak_memset(ymm_hi, 0, 256);
    *mask = TWEAK_XSTATE_X87 | TWEAK_XSTATE_SSE;
    if (arch_fpu_xfeatures() & TWEAK_XSTATE_AVX) {
        arch_fpu_get_ymm_hi(area, ymm_hi);
        *mask |= TWEAK_XSTATE_AVX;
    }
}

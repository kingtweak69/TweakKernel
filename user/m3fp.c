#include "tweak.h"
/* M3 asserted that FP/SIMD was trapped (#NM) because no FP ownership existed.
 * M4 gives every thread its own x87/SSE state, so this workload now proves
 * an FP exception is contained instead: unmask x87 divide-by-zero, divide,
 * and let the next waiting FP instruction raise #MF (vector 16, CR0.NE). */
void main(void) {
    unsigned short cw = 0x037Bu; /* default control word with ZM clear */
    __asm__ volatile("fninit\n\t"
                     "fldcw %0\n\t"
                     "fld1\n\t"
                     "fldz\n\t"
                     "fdivrp\n\t"
                     "fwait" ::"m"(cw)
                     : "memory");
    tweak_write("m3: FAIL fp\n", 12);
    tweak_exit(2);
}

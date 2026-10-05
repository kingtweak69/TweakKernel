#include "tweak.h"
void main(void) {
    __asm__ volatile("xor %%edx, %%edx; mov $1, %%eax; xor %%ecx, %%ecx; div %%ecx"
                     ::: "rax", "rcx", "rdx");
    tweak_write("m3: FAIL div\n", 13);
    tweak_exit(2);
}

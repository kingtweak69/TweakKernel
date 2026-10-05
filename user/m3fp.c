#include "tweak.h"
void main(void) {
    __asm__ volatile("fninit");
    tweak_write("m3: FAIL fp\n", 12);
    tweak_exit(2);
}

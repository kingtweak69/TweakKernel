#include "tweak.h"
void main(void) {
    long h = tweak_map(4096);
    if (h <= 0 || tweak_protect(h, TWEAK_PROT_READ)) tweak_exit(1);
    *(volatile char *)tweak_handle(h) = 'x';
    tweak_write("m3: FAIL ro\n", 12);
    tweak_exit(2);
}

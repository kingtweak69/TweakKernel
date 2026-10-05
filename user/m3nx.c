#include "tweak.h"
void main(void) {
    long h = tweak_map(4096);
    if (h <= 0) tweak_exit(1);
    char *p = (char *)tweak_handle(h);
    p[0] = (char)0xC3;
    ((void (*)(void))p)();
    tweak_write("m3: FAIL nx\n", 12);
    tweak_exit(2);
}

#include "tweak.h"

static void write_str(const char *text) {
    unsigned long len = 0;
    while (text[len] != 0) {
        len++;
    }
    tweak_write(text, len);
}

void main(void) {
    write_str("worker: enter\n");
    unsigned long start = tweak_ticks();
    while (tweak_ticks() - start < 3) {
        for (volatile int spin = 0; spin < 200000; spin++) {
        }
    }
    write_str("worker: exit\n");
    tweak_exit(0);
}

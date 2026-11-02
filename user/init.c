#include "tweak.h"

static void write_str(const char *text) {
    unsigned long len = 0;
    while (text[len] != 0) {
        len++;
    }
    tweak_write(text, len);
}

void main(void) {
    write_str("init: enter\n");
    long handle = tweak_map(4096);
    if (handle <= 0) {
        write_str("init: map failed\n");
        tweak_exit(1);
    }
    long addr = tweak_handle(handle);
    if (addr <= 0) {
        write_str("init: handle failed\n");
        tweak_exit(1);
    }
    *(volatile unsigned long *)addr = 0x545745414BULL;
    write_str("init: mapped\n");
    /* 0x7FFF: a call number that will never be assigned (new calls take 99, 100, ...). */
    if (tweak_handle(0) >= 0 || tweak_call(0x7FFF) >= 0) {
        write_str("init: invalid accepted\n");
        tweak_exit(1);
    }
    /* Checks are done. Stay runnable so the PIT can preempt before exit. */
    unsigned long start = tweak_ticks();
    while (tweak_ticks() - start < 2) {
        for (volatile int spin = 0; spin < 200000; spin++) {
        }
    }
    tweak_exit(0);
}

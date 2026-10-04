#include "tweak.h"

static void write_str(const char *text) {
    unsigned long len = 0;
    while (text[len] != 0) {
        len++;
    }
    tweak_write(text, len);
}

void main(void) {
    write_str("fault: enter\n");
    *(volatile unsigned *)0x1000 = 0xdead;
    write_str("fault: leaked\n");
}

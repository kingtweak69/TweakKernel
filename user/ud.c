#include "tweak.h"

static void write_str(const char *text) {
    unsigned long len = 0;
    while (text[len] != 0) {
        len++;
    }
    tweak_write(text, len);
}

void main(void) {
    write_str("ud: enter\n");
    __asm__ volatile("ud2");
    write_str("ud: leaked\n");
}

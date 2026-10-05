#include "tweak.h"

static void write_str(const char *text) {
    unsigned long len = 0;
    while (text[len] != 0) {
        len++;
    }
    tweak_write(text, len);
}

void main(void) {
    if (tweak_sleep(2) != 0) {
        tweak_exit(1);
    }
    write_str("orphan: child\n");
    tweak_exit(0);
}

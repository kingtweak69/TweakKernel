#include "m4lib.h"

/* A fault while handling a fault terminates the process; no recursion. */
static void bad_handler(TweakExceptionRecord *r) {
    (void)r;
    *(volatile long *)0x1000 = 1;
    tweak_exit(70);
}

void main(void) {
    CHECK(tweak_exc_handler((void *)bad_handler) == 0);
    *(volatile long *)0x2000 = 1;
    tweak_exit(71);
}

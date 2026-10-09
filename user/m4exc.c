#include "m4lib.h"

/* A fault while handling a fault terminates the process; no recursion.
 * Outcomes are distinguishable: the original fault is #PF (14), the fault
 * inside the handler is #UD (6). Correct kernel: reason FAULT, detail 6.
 * Handler never invoked: detail 14. Handler re-entered: exit status 72. */
static volatile int g_entries;

static void bad_handler(TweakExceptionRecord *r) {
    (void)r;
    if (g_entries++ > 0) tweak_exit(72);
    __asm__ volatile("ud2");
    tweak_exit(70);
}

void main(void) {
    CHECK(tweak_exc_handler((void *)bad_handler) == 0);
    *(volatile long *)0x2000 = 1;
    tweak_exit(71);
}

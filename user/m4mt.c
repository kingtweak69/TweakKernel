#include "m4lib.h"

/* Multi-threaded process used to prove coordinated termination. */
static long g_event;

static long wait_forever(long ev) {
    tweak_wait_one(ev, TWEAK_WAIT_INFINITE);
    return 50;
}

static long sleeper(long ticks) {
    tweak_sleep((unsigned long)ticks);
    return 51;
}

static long spinner(long unused) {
    (void)unused;
    for (;;) tweak_yield();
    return 52;
}

static long last_exit(long unused) {
    (void)unused;
    tweak_sleep(3);
    tweak_thread_exit(11);
    return 53;
}

void main(void) {
    long inbox = m4_find(TWEAK_HANDLE_PORT, 8 /* RECV */);
    long reply = tweak_inherit();
    char mode;
    CHECK(tweak_recv(inbox, &mode, 1) == 1);
    g_event = tweak_event_create(TWEAK_EVENT_MANUAL);
    CHECK(g_event > 0);
    if (mode == 'l') {
        CHECK(m4_thread(last_exit, 0, 0, 0, 0) > 0);
        tweak_thread_exit(3); /* not last: the process keeps running */
    }
    CHECK(m4_thread(wait_forever, g_event, 0, 0, 0) > 0);
    CHECK(m4_thread(sleeper, 1000, 0, 0, 0) > 0);
    if (mode == 'x') {
        CHECK(m4_thread(spinner, 0, 0, 0, 0) > 0);
        tweak_sleep(2);
        tweak_exit(5); /* ends all four threads */
    }
    CHECK(reply > 0 && tweak_send(reply, "r", 1) == 1);
    tweak_wait_one(g_event, TWEAK_WAIT_INFINITE);
    tweak_exit(6);
}

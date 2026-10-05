#include "tweak.h"

static void write_str(const char *text) {
    unsigned long len = 0;
    while (text[len] != 0) {
        len++;
    }
    tweak_write(text, len);
}

static int name_len(const char *text) {
    int len = 0;
    while (text[len] != 0) {
        len++;
    }
    return len;
}

void main(void) {
    long abi = tweak_abi();
    if (abi != 2) {
        tweak_exit(1);
    }
    write_str("abi: 2\n");
    /* Block first so the PIT can still preempt the M1 programs. */
    if (tweak_sleep(2) != 0) {
        tweak_exit(1);
    }
    write_str("sleep: woke\n");

    long anon = tweak_anon(4096, TWEAK_PROT_READ | TWEAK_PROT_WRITE);
    if (anon <= 0) {
        tweak_exit(1);
    }
    long addr = tweak_handle(anon);
    if (addr <= 0) {
        tweak_exit(1);
    }
    *(volatile unsigned char *)addr = 0x5A;
    if (tweak_unmap(anon) != 0) {
        tweak_exit(1);
    }
    write_str("anon: unmapped\n");

    if (tweak_spawn("no-such", 7, 0) >= 0) {
        tweak_exit(1);
    }
    write_str("spawn: rejected\n");

    long port = tweak_port();
    if (port <= 0) {
        tweak_exit(1);
    }
    for (int n = 0; n < 4; n++) {
        long child = tweak_spawn("m2-child", (unsigned long)name_len("m2-child"), port);
        if (child <= 0) {
            tweak_exit(1);
        }
        char buf[4];
        long got = tweak_recv(port, buf, 4);
        if (got != 4 || buf[0] != 'p' || buf[1] != 'i' || buf[2] != 'n' || buf[3] != 'g') {
            tweak_exit(1);
        }
        if (tweak_wait(child) != 42) {
            tweak_exit(1);
        }
        if (tweak_wait(child) >= 0) {
            tweak_exit(1);
        }
        write_str("wait: stale\n");
    }
    long hold = tweak_spawn("m2-hold", (unsigned long)name_len("m2-hold"), 0);
    if (hold <= 0) {
        tweak_exit(1);
    }
    write_str("orphan: spawned\n");
    tweak_exit(0);
}

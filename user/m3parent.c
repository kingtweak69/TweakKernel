#include "tweak.h"
#define CHECK(c) do { if (!(c)) { tweak_write("m3: FAIL\n", 9); tweak_exit(__LINE__); } } while (0)
#define SAY(s) tweak_write(s, sizeof(s)-1)
#define RW (TWEAK_PROT_READ | TWEAK_PROT_WRITE)
#define RX (TWEAK_PROT_READ | TWEAK_PROT_EXEC)

void main(void) {
    CHECK(tweak_abi() == 2);
    CHECK(tweak_write((const char *)0, 1) == -TWEAK_ERR_FAULT);
    CHECK(tweak_write((const char *)0xFFFFFFFF80000000UL, 4) == -TWEAK_ERR_FAULT);
    CHECK(tweak_write((const char *)0x800000000000UL, 4) == -TWEAK_ERR_FAULT);
    CHECK(tweak_write((const char *)-2UL, 4) == -TWEAK_ERR_FAULT);
    CHECK(tweak_write("", 257) == -TWEAK_ERR_INVAL);
    CHECK(tweak_map(0) == -TWEAK_ERR_INVAL);
    CHECK(tweak_map(-1UL) == -TWEAK_ERR_INVAL);
    CHECK(tweak_anon(4096, 7) == -TWEAK_ERR_INVAL);
    CHECK(tweak_anon(4096, 0) == -TWEAK_ERR_INVAL);
    CHECK(tweak_anon(4096, 8) == -TWEAK_ERR_INVAL);
    CHECK(tweak_close(0) == -TWEAK_ERR_BADH);
    CHECK(tweak_protect(-1, RW) == -TWEAK_ERR_BADH);
    CHECK(tweak_spawn("m2-child\0junk", 13, 0) == -TWEAK_ERR_INVAL);
    long h = tweak_map(8192);
    CHECK(h > 0);
    char *p = (char *)tweak_handle(h);
    p[0] = 'x'; p[8191] = 'z';
    CHECK(tweak_write(p + 8191, 2) == -TWEAK_ERR_FAULT);
    long port = tweak_port();
    CHECK(port > 0);
    CHECK(tweak_protect(h, 7) == -TWEAK_ERR_INVAL);
    CHECK(tweak_protect(h, TWEAK_PROT_READ) == 0);
    CHECK(p[0] == 'x' && p[8191] == 'z');
    CHECK(tweak_recv(port, p, 4) == -TWEAK_ERR_FAULT);
    CHECK(tweak_send(port, p + 8191, 2) == -TWEAK_ERR_FAULT);
    CHECK(tweak_protect(h, RW) == 0);
    CHECK(tweak_send(port, "data", 4) == 4);
    CHECK(tweak_recv(port, p, 4) == 4 && p[0] == 'd' && p[3] == 'a');
    /* W^X transition: emit a tiny x86_64 return-42 function while writable. */
    p[0] = (char)0xB8; p[1] = 42; p[2] = 0; p[3] = 0; p[4] = 0; p[5] = (char)0xC3;
    CHECK(tweak_protect(h, RX) == 0);
    CHECK(((int (*)(void))p)() == 42);
    CHECK(tweak_protect(h, RW) == 0);
    p[0] = 'q';
    CHECK(tweak_close(h) == 0);
    CHECK(tweak_write(p, 1) == -TWEAK_ERR_FAULT);
    CHECK(tweak_close(h) == -TWEAK_ERR_BADH && tweak_handle(h) == -TWEAK_ERR_BADH);
    h = tweak_anon(4096, TWEAK_PROT_READ);
    CHECK(h > 0 && tweak_unmap(h) == -TWEAK_ERR_PERM);
    CHECK(tweak_close(h) == 0);
    SAY("m3: copy and protect\n");

    /* More allocations than the entire old bump window, with zero-fill reuse. */
    long old = h;
    for (int i = 0; i < 600; i++) {
        h = tweak_map(4096);
        CHECK(h > 0 && h != old);
        p = (char *)tweak_handle(h);
        CHECK(p[0] == 0 && p[4095] == 0);
        p[0] = 'a'; p[4095] = 'b';
        CHECK(tweak_unmap(h) == 0 && tweak_handle(h) == -TWEAK_ERR_BADH);
        old = h;
    }
    long a = tweak_map(1UL << 20), b = tweak_map(1UL << 20);
    CHECK(a > 0 && b > 0 && tweak_map(1) == -TWEAK_ERR_NOMEM);
    CHECK(tweak_handle(a) != tweak_handle(b));
    CHECK(tweak_close(a) == 0);
    a = tweak_map(1UL << 20);
    CHECK(a > 0 && tweak_close(a) == 0 && tweak_close(b) == 0);
    SAY("m3: vm reuse and exhaustion\n");

    long send = tweak_dup_port(port, TWEAK_RIGHT_SEND);
    CHECK(send > 0 && tweak_dup_port(send, TWEAK_RIGHT_RECV) == -TWEAK_ERR_PERM);
    CHECK(tweak_dup_port(port, 0) == -TWEAK_ERR_PERM);
    CHECK(tweak_dup_port(port, 1UL << 32) == -TWEAK_ERR_PERM);
    char buf[64];
    CHECK(tweak_recv(send, buf, 4) == -TWEAK_ERR_PERM);
    CHECK(tweak_protect(port, RW) == -TWEAK_ERR_BADH);
    CHECK(tweak_send(send, buf, 0) == -TWEAK_ERR_INVAL);
    CHECK(tweak_send(send, buf, 65) == -TWEAK_ERR_INVAL);
    CHECK(tweak_recv(port, buf, 65) == -TWEAK_ERR_INVAL);
    for (int i = 0; i < 64; i++) buf[i] = (char)i;
    for (int i = 0; i < 4; i++) CHECK(tweak_send(send, buf, 64) == 64);
    CHECK(tweak_send(send, buf, 64) == -TWEAK_ERR_AGAIN);
    CHECK(tweak_recv(port, (char *)0x400000, 64) == -TWEAK_ERR_FAULT);
    CHECK(tweak_recv(port, (char *)0, 1) == -TWEAK_ERR_FAULT);
    for (int i = 0; i < 4; i++) CHECK(tweak_recv(port, buf, 64) == 64 && buf[63] == 63);
    CHECK(tweak_close(send) == 0 && tweak_send(send, buf, 1) == -TWEAK_ERR_BADH);
    long ids[16]; int n = 0;
    while ((h = tweak_dup_port(port, TWEAK_RIGHT_SEND)) > 0) { CHECK(n < 16); ids[n++] = h; }
    CHECK(h == -TWEAK_ERR_NOMEM && n == 15);
    for (int i = 0; i < n; i++) CHECK(tweak_close(ids[i]) == 0);
    CHECK(tweak_close(port) == 0);
    for (int round = 0; round < 3; round++) {
        for (int i = 0; i < 8; i++) { ids[i] = tweak_port(); CHECK(ids[i] > 0); }
        CHECK(tweak_port() == -TWEAK_ERR_NOMEM);
        for (int i = 0; i < 8; i++) {
            CHECK(tweak_send(ids[i], buf, 64) == 64);
            CHECK(tweak_close(ids[i]) == 0);
        }
    }
    SAY("m3: handles and queues\n");

    for (int i = 0; i < 4; i++) {
        port = tweak_port(); CHECK(port > 0);
        long child = tweak_spawn("m3-sender", 9, port); CHECK(child > 0);
        CHECK(tweak_recv(port, buf, 64) == 64 && buf[0] == 0 && buf[63] == 63);
        CHECK(tweak_wait(child) == 43);
        CHECK(tweak_close(port) == 0);
    }
    /* Explicit close of a live child handle detaches; no zombie consumes slots. */
    for (int i = 0; i < 10; i++) {
        long child = tweak_spawn("m3-hold", 7, 0); CHECK(child > 0);
        CHECK(tweak_close(child) == 0 && tweak_wait(child) == -TWEAK_ERR_BADH);
        CHECK(tweak_sleep(3) == 0);
    }
    /* Also close a zombie without collecting its exit status. */
    long child = tweak_spawn("m3-hold", 7, 0); CHECK(child > 0);
    CHECK(tweak_sleep(3) == 0 && tweak_close(child) == 0);
    const char *names[] = {"m3-ro", "m3-nx", "m3-div", "m3-fp"};
    unsigned long lens[] = {5, 5, 6, 5};
    for (int i = 0; i < 4; i++) {
        child = tweak_spawn(names[i], lens[i], 0); CHECK(child > 0);
        CHECK(tweak_wait(child) == -1);
    }
    SAY("m3: lifecycle and faults\n");
    tweak_exit(0);
}

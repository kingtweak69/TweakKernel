/* M6 ring-3 acceptance: what a terminal emulator needs, end to end on real
 * hardware paths (QEMU): a terminal channel to tsh started with SPAWN_EX,
 * the framebuffer mapped and drawn, and the PS/2 keyboard read (scripts/
 * qemu.sh types into the guest when it sees "m6: keyboard ready"). */
#include "m6lib.h"

static long g_host;
static char g_out[8192];
static unsigned long g_got;

/* Collects tsh output until needle appears (or about 5 s pass). */
static int expect(const char *needle) {
    unsigned long nl = m4_len(needle);
    unsigned long start = tweak_ticks();
    for (;;) {
        for (unsigned long i = 0; i + nl <= g_got; i++) {
            if (m6_eq(g_out + i, needle, nl)) {
                /* Keep what follows the match for the next expect. */
                unsigned long cut = i + nl, k = 0;
                while (cut + k < g_got) {
                    g_out[k] = g_out[cut + k];
                    k++;
                }
                g_got = k;
                return 1;
            }
        }
        if (tweak_ticks() - start > 500) return 0;
        if (g_got == sizeof(g_out)) g_got = 0;
        long n = tweak_term_read(g_host, g_out + g_got, sizeof(g_out) - g_got);
        if (n > 0) {
            g_got += (unsigned long)n;
        } else if (n == -TWEAK_ERR_AGAIN) {
            tweak_wait_one(g_host, 50);
        } else {
            return 0;
        }
    }
}

static void send(const char *s) { CHECK(term_say(g_host, s) == (long)m4_len(s)); }

static void test_term(void) {
    long ends[2];
    CHECK(tweak_term_create(ends) == 0);
    g_host = ends[0];
    long client = ends[1];
    CHECK((tweak_handle_info(g_host) >> 32) == TWEAK_HANDLE_TERM);
    CHECK(tweak_term_control(g_host, TWEAK_TERM_RESIZE, 100u | (30u << 16)) == 0);
    long sh = tweak_spawn_ex("tsh", 3, &client, 1);
    CHECK(sh > 0);
    CHECK(tweak_close(client) == 0);
    CHECK(expect("Type "));
    CHECK(expect("$ "));
    send("echo m6-hello\r");
    CHECK(expect("m6-hello\r\n"));
    send("size\r");
    CHECK(expect("100x30"));
    /* Hidden input: tsh switches the mode for the password and back. */
    send("secret\r");
    CHECK(expect("Password: "));
    TweakTermInfo info;
    unsigned long t0 = tweak_ticks();
    do {
        CHECK(tweak_term_query(g_host, &info) == 0);
        if (info.mode != TWEAK_TERM_MODE_HIDDEN_INPUT) tweak_sleep(1);
    } while (info.mode != TWEAK_TERM_MODE_HIDDEN_INPUT && tweak_ticks() - t0 < 300);
    CHECK(info.mode == TWEAK_TERM_MODE_HIDDEN_INPUT);
    send("hunter2\r");
    CHECK(expect("got 7 characters"));
    CHECK(tweak_term_query(g_host, &info) == 0 && info.mode == 0);
    /* The password was never echoed. */
    for (unsigned long i = 0; i + 7 <= g_got; i++) CHECK(!m6_eq(g_out + i, "hunter2", 7));
    /* Interrupt: typed-ahead input is dropped, a fresh prompt follows. */
    send("echo never");
    CHECK(tweak_term_control(g_host, TWEAK_TERM_INTERRUPT, 0) == 0);
    CHECK(expect("^C\r\n"));
    CHECK(expect("$ "));
    send("bogus\r");
    CHECK(expect("not a built-in"));
    send("exit 7\r");
    CHECK(tweak_wait_one(sh, 1000) == 0);
    TweakExitInfo ex;
    CHECK(tweak_exit_info(sh, &ex, sizeof(ex)) == 0 && ex.status == 7 && ex.reason == TWEAK_EXIT_NORMAL);
    CHECK(tweak_close(sh) == 0);
    /* Hang-up: drained, then STATE. */
    char tmp[64];
    while (tweak_term_read(g_host, tmp, sizeof(tmp)) > 0) {
    }
    CHECK(tweak_term_read(g_host, tmp, sizeof(tmp)) == -TWEAK_ERR_STATE);
    CHECK(tweak_term_write(g_host, "x", 1) == -TWEAK_ERR_STATE);
    CHECK(tweak_close(g_host) == 0);
    say("m6: terminal channel and tsh\n");
}

static void test_fb(void) {
    TweakFbInfo fb;
    long h = tweak_fb_acquire(&fb);
    CHECK(h > 0 && (tweak_handle_info(h) >> 32) == TWEAK_HANDLE_FB);
    CHECK(fb.width > 0 && fb.height > 0 && fb.stride >= fb.width && fb.size >= (unsigned long)fb.stride * fb.height * 4);
    CHECK(tweak_fb_acquire(&fb) == -TWEAK_ERR_STATE);
    TweakVmInfo vi;
    CHECK(tweak_vm_query(fb.va, &vi, sizeof(vi)) == 0 && vi.type == TWEAK_VM_TYPE_DEVICE);
    /* A gradient with a frame; read a pixel back. */
    volatile unsigned int *px = (volatile unsigned int *)fb.va;
    for (unsigned y = 0; y < fb.height; y++) {
        for (unsigned x = 0; x < fb.width; x++) {
            unsigned r = x * 255 / fb.width, g = y * 255 / fb.height, b = 0x40;
            unsigned v = fb.format == 1 ? (r << 16 | g << 8 | b) : (b << 16 | g << 8 | r);
            if (x < 4 || y < 4 || x >= fb.width - 4 || y >= fb.height - 4) v = 0xFFFFFF;
            px[(unsigned long)y * fb.stride + x] = v;
        }
    }
    CHECK(px[0] == 0xFFFFFF && px[(unsigned long)10 * fb.stride + 10] != 0xFFFFFF);
    unsigned long base = fb.va & ~0xFFFUL;
    CHECK(tweak_close(h) == 0);
    CHECK(tweak_section_unmap(base) == 0);
    CHECK(tweak_vm_query(fb.va, &vi, sizeof(vi)) == 0 && vi.type != TWEAK_VM_TYPE_DEVICE);
    /* Released: acquirable again. */
    h = tweak_fb_acquire(&fb);
    CHECK(h > 0);
    CHECK(tweak_close(h) == 0 && tweak_section_unmap(fb.va & ~0xFFFUL) == 0);
    say("m6: framebuffer\n");
}

static void test_keyboard(void) {
    long h = tweak_input_open();
    CHECK(h > 0 && (tweak_handle_info(h) >> 32) == TWEAK_HANDLE_INPUT);
    CHECK(tweak_input_open() == -TWEAK_ERR_STATE);
    unsigned char codes[64];
    CHECK(tweak_input_read(h, codes, sizeof(codes)) == -TWEAK_ERR_AGAIN);
    say("m6: keyboard ready\n");
    /* qemu.sh sends "a" then "b": set-1 make/break 1E 9E 30 B0. On real
     * hardware a person types them, and other bytes can come first (the
     * release of the Enter that picked the boot entry, say), so look for
     * the sequence anywhere in what arrives within 20 s. */
    say("m6: press a, then b\n");
    static const unsigned char want[4] = {0x1E, 0x9E, 0x30, 0xB0};
    unsigned long got = 0;
    int found = 0;
    unsigned long start = tweak_ticks();
    while (!found && tweak_ticks() - start < 2000) {
        if (tweak_wait_one(h, 100) != 0) continue;
        if (got > sizeof(codes) - 8) {
            for (unsigned long i = 0; i < 3; i++) codes[i] = codes[got - 3 + i];
            got = 3;
        }
        long n = tweak_input_read(h, codes + got, sizeof(codes) - got);
        CHECK(n > 0);
        got += (unsigned long)n;
        for (unsigned long i = 0; !found && i + 4 <= got; i++) {
            found = codes[i] == want[0] && codes[i + 1] == want[1] && codes[i + 2] == want[2] && codes[i + 3] == want[3];
        }
    }
    CHECK(found);
    CHECK(tweak_close(h) == 0);
    say("m6: keyboard scancodes\n");
}

int main(void) {
    test_term();
    test_fb();
    test_keyboard();
    say("m6: done\n");
    return 0;
}

/* tsh: the TweakKernel shell.
 *
 * Runs on the client end of a terminal channel, handed over by its parent
 * through SPAWN_EX (INHERIT_EX(0)). The channel has no line discipline, so
 * tsh does its own: it echoes what it reads, edits the line (backspace,
 * ^U), turns ^C and the host's INTERRUPT into a fresh prompt, and treats ^D
 * on an empty line or an EOF as "exit". Output uses CR LF.
 *
 * Built-ins only; there is no filesystem to run programs from yet. */
#include "m6lib.h"

#define LINE_MAX 256

static long g_term;
static unsigned g_cols = 80, g_rows = 25;

static void out(const char *s) {
    if (term_say(g_term, s) < 0) tweak_exit(0); /* host gone */
}

static void outn(const char *s, unsigned long n) {
    if (term_write_all(g_term, s, n) < 0) tweak_exit(0);
}

static void out_num(unsigned long v) {
    char tmp[24];
    int k = 0;
    do {
        tmp[k++] = (char)('0' + v % 10);
        v /= 10;
    } while (v && k < 24);
    char buf[24];
    int n = 0;
    while (k) buf[n++] = tmp[--k];
    outn(buf, (unsigned long)n);
}

static void refresh_size(void) {
    TweakTermInfo info;
    if (tweak_term_query(g_term, &info) == 0) {
        g_cols = info.cols;
        g_rows = info.rows;
    }
}

static void prompt(void) {
    out("\x1b[38;5;178mtweak\x1b[0m:\x1b[38;5;110m~\x1b[0m$ ");
}

/* --------------------------------------------------------------- input */

enum { IN_CHAR, IN_EOF, IN_INTERRUPT, IN_GONE };

static unsigned char g_buf[512];
static long g_len, g_pos;

/* Next input byte, waiting as needed. Control events win over queued bytes
 * (an interrupt has already flushed them). */
static int next(unsigned char *c) {
    for (;;) {
        long ev = tweak_term_control(g_term, TWEAK_TERM_TAKE_EVENTS, 0);
        if (ev > 0) {
            if (ev & TWEAK_TERM_EV_RESIZE) refresh_size();
            if (ev & TWEAK_TERM_EV_INTERRUPT) {
                g_len = g_pos = 0;
                return IN_INTERRUPT;
            }
        }
        if (g_pos < g_len) {
            *c = g_buf[g_pos++];
            return IN_CHAR;
        }
        long n = tweak_term_read(g_term, g_buf, sizeof(g_buf));
        if (n > 0) {
            g_len = n;
            g_pos = 0;
            continue;
        }
        if (n == 0) return IN_EOF;
        if (n != -TWEAK_ERR_AGAIN) return IN_GONE;
        tweak_wait_one(g_term, TWEAK_WAIT_INFINITE);
    }
}

/* Reads one line. Returns its length, -1 on ^C, -2 on EOF / hang-up.
 * hidden: nothing is echoed (a password). */
static long read_line(char *line, int hidden) {
    long n = 0;
    int esc = 0; /* swallowing an escape sequence (arrow keys and such) */
    for (;;) {
        unsigned char c;
        int r = next(&c);
        if (r == IN_INTERRUPT) {
            out("^C\r\n");
            return -1;
        }
        if (r != IN_CHAR) return -2;
        if (esc == 1) {
            esc = (c == '[' || c == 'O') ? 2 : 0;
            continue;
        }
        if (esc == 2) {
            if (c >= 0x40 && c <= 0x7E) esc = 0;
            continue;
        }
        switch (c) {
        case 0x1B:
            esc = 1;
            break;
        case '\r':
        case '\n':
            out("\r\n");
            line[n] = 0;
            return n;
        case 0x03: /* ^C typed as a byte */
            out("^C\r\n");
            return -1;
        case 0x04: /* ^D */
            if (n == 0) {
                out("\r\n");
                return -2;
            }
            break;
        case 0x7F:
        case 0x08:
            if (n > 0) {
                n--;
                if (!hidden) out("\b \b");
            }
            break;
        case 0x15: /* ^U */
            if (!hidden) {
                while (n > 0) {
                    out("\b \b");
                    n--;
                }
            }
            n = 0;
            break;
        case 0x0C: /* ^L */
            if (!hidden) {
                out("\x1b[2J\x1b[H");
                prompt();
                outn(line, (unsigned long)n);
            }
            break;
        default:
            if (c >= 0x20 && n < LINE_MAX - 1) {
                line[n++] = (char)c;
                if (!hidden) outn((const char *)&c, 1);
            }
            break;
        }
    }
}

/* ------------------------------------------------------------ commands */

static int word(const char *line, const char *w, const char **rest) {
    unsigned long k = 0;
    while (w[k]) {
        if (line[k] != w[k]) return 0;
        k++;
    }
    if (line[k] != 0 && line[k] != ' ') return 0;
    while (line[k] == ' ') k++;
    *rest = line + k;
    return 1;
}

static long parse_num(const char *s) {
    long v = 0;
    int any = 0;
    while (*s >= '0' && *s <= '9') {
        v = v * 10 + (*s++ - '0');
        any = 1;
    }
    return any ? v : -1;
}

static void cmd_help(void) {
    out("built-ins:\r\n"
        "  help          this list\r\n"
        "  echo TEXT     print TEXT\r\n"
        "  clear         clear the screen\r\n"
        "  uptime        time since boot\r\n"
        "  size          terminal size\r\n"
        "  colors        the 16 ANSI colours\r\n"
        "  secret        a password prompt (input hidden)\r\n"
        "  about         what this is\r\n"
        "  exit [N]      leave with status N\r\n");
}

static void cmd_uptime(void) {
    unsigned long t = tweak_ticks(); /* 100 Hz */
    out("up ");
    out_num(t / 100);
    out(".");
    out_num((t / 10) % 10);
    out(" s (");
    out_num(t);
    out(" ticks)\r\n");
}

static void cmd_colors(void) {
    /* Backgrounds 40-47, then the bright 100-107. */
    for (int bright = 0; bright < 2; bright++) {
        for (int i = 0; i < 8; i++) {
            char seq[12];
            int n = 0;
            seq[n++] = 0x1B;
            seq[n++] = '[';
            if (bright) {
                seq[n++] = '1';
                seq[n++] = '0';
            } else {
                seq[n++] = '4';
            }
            seq[n++] = (char)('0' + i);
            seq[n++] = 'm';
            seq[n++] = ' ';
            seq[n++] = ' ';
            seq[n++] = ' ';
            outn(seq, (unsigned long)n);
        }
        out("\x1b[0m\r\n");
    }
}

static void cmd_secret(void) {
    char pw[LINE_MAX];
    out("Password: ");
    tweak_term_control(g_term, TWEAK_TERM_SET_MODE, TWEAK_TERM_MODE_HIDDEN_INPUT);
    long n = read_line(pw, 1);
    tweak_term_control(g_term, TWEAK_TERM_SET_MODE, 0);
    if (n < 0) return;
    out("got ");
    out_num((unsigned long)n);
    out(n == 1 ? " character\r\n" : " characters\r\n");
    for (long i = 0; i < n; i++) pw[i] = 0;
}

int main(void) {
    g_term = tweak_inherit_ex(0);
    if (g_term < 0) {
        say("tsh: no terminal\n");
        return 1;
    }
    refresh_size();
    out("\x1b[1mtsh\x1b[0m on TweakKernel. Type \x1b[1mhelp\x1b[0m.\r\n");
    char line[LINE_MAX];
    for (;;) {
        prompt();
        long n = read_line(line, 0);
        if (n == -1) continue;
        if (n == -2) return 0;
        while (n > 0 && line[n - 1] == ' ') line[--n] = 0;
        const char *s = line;
        while (*s == ' ') s++;
        const char *rest;
        if (*s == 0) continue;
        if (word(s, "help", &rest)) {
            cmd_help();
        } else if (word(s, "echo", &rest)) {
            out(rest);
            out("\r\n");
        } else if (word(s, "clear", &rest)) {
            out("\x1b[2J\x1b[H");
        } else if (word(s, "uptime", &rest)) {
            cmd_uptime();
        } else if (word(s, "size", &rest)) {
            refresh_size();
            out_num(g_cols);
            out("x");
            out_num(g_rows);
            out("\r\n");
        } else if (word(s, "colors", &rest)) {
            cmd_colors();
        } else if (word(s, "secret", &rest)) {
            cmd_secret();
        } else if (word(s, "about", &rest)) {
            out("TweakShell drawing to the framebuffer, TweakKernel underneath,\r\n"
                "tsh on a terminal channel. No Linux, no X11, no Wayland.\r\n");
        } else if (word(s, "exit", &rest)) {
            long v = parse_num(rest);
            tweak_exit(v < 0 ? 0 : v); /* start.S ignores main's return value */
        } else {
            out("tsh: ");
            out(s);
            out(": not a built-in (try help)\r\n");
        }
    }
}

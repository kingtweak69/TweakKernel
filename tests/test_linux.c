/* Classifies real static Linux binaries against a Tweak-native PIE.
 * Execution of those binaries is the QEMU boot, not this harness. */
#include "tweak/elfexe.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned g_checks, g_fails;

#define CHECK(c)                                                                                                       \
    do {                                                                                                               \
        g_checks++;                                                                                                    \
        if (!(c)) {                                                                                                    \
            g_fails++;                                                                                                 \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);                                              \
        }                                                                                                              \
    } while (0)

static unsigned char *slurp(const char *path, unsigned long *out) {
    FILE *f = fopen(path, "rb");
    if (!f) {
        perror(path);
        exit(1);
    }
    if (fseek(f, 0, SEEK_END) != 0) {
        exit(1);
    }
    long n = ftell(f);
    if (n < 64) {
        fprintf(stderr, "%s: too small\n", path);
        exit(1);
    }
    rewind(f);
    unsigned char *b = malloc((unsigned long)n);
    if (!b || fread(b, 1, (unsigned long)n, f) != (unsigned long)n) {
        exit(1);
    }
    fclose(f);
    *out = (unsigned long)n;
    return b;
}

static void classify(const char *path, int want_linux) {
    unsigned long n = 0;
    unsigned char *b = slurp(path, &n);
    ElfExe e;
    unsigned long hdr = n < 65536 ? n : 65536;
    int rc = elfexe_parse(b, hdr, n, &e);
    if (rc != ELFEXE_OK) {
        fprintf(stderr, "%s: %s (%s)\n", path, elfexe_strerror(rc), e.error ? e.error : "");
    }
    CHECK(rc == ELFEXE_OK);
    CHECK(e.linux_abi == (unsigned)want_linux);
    CHECK(!e.has_interp);
    if (want_linux) {
        CHECK(!e.pie); /* milestone-1 binaries are ET_EXEC, the musl -static default */
        CHECK(e.lo == 0x400000);
    }
    printf("  %s: %s pie=%d entry=%lx segs=%u\n", path, e.linux_abi ? "linux" : "native", e.pie,
           (unsigned long)e.entry, e.nseg);
    free(b);
}

int main(int argc, char **argv) {
    if (argc != 4) {
        fprintf(stderr, "usage: %s hello busybox native-hello\n", argv[0]);
        return 1;
    }
    classify(argv[1], 1);
    classify(argv[2], 1);
    classify(argv[3], 0);
    printf("linux classify: %u checks, %u failed\n", g_checks, g_fails);
    return g_fails ? 1 : 0;
}

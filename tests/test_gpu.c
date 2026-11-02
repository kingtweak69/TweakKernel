/* 0.17.0 host tests: the AMD IP discovery parser (kernel/core/amdip.c) on
 * tables built here the way the GPU firmware lays them out (binary header
 * v1 and v2; discovery table v3 and v4 with 64-bit bases), corrupted
 * copies, and a mutation fuzzer that must never read out of bounds. */
#include "tweak/amdip.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_fail, g_checks;
#define CHECK(c)                                                                                                       \
    do {                                                                                                               \
        g_checks++;                                                                                                    \
        if (!(c)) {                                                                                                    \
            g_fail++;                                                                                                  \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);                                              \
        }                                                                                                              \
    } while (0)

static void w16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void w32(uint8_t *p, uint32_t v) { w16(p, v); w16(p + 2, v >> 16); }
static uint16_t sum(const uint8_t *p, uint32_t n) {
    uint32_t s = 0;
    for (uint32_t i = 0; i < n; i++) s += p[i];
    return (uint16_t)s;
}

typedef struct { uint16_t hw; uint8_t inst, maj, min, rev; } Ent;

/* Phoenix-like (Radeon 780M) block list. */
static const Ent PHX[] = {
    {11, 0, 11, 0, 1}, {255, 0, 13, 0, 4}, {1, 0, 13, 0, 4}, {42, 0, 6, 0, 1}, {271, 0, 3, 1, 4},
    {12, 0, 4, 0, 2}, {34, 0, 3, 3, 0}, {35, 0, 3, 3, 0}, {40, 0, 6, 0, 1}, {41, 0, 6, 0, 0},
    {108, 0, 7, 7, 0}, {44, 0, 4, 1, 0}, {12, 1, 4, 0, 2},
};

/* Builds a discovery binary into buf (AMDIP_TMR_SIZE); returns its size. */
static uint32_t build(uint8_t *buf, int bin_major, int table_version, int addr64, const Ent *e, int n, int dies) {
    memset(buf, 0, AMDIP_TMR_SIZE);
    const uint32_t list = bin_major >= 2 ? 16 : 12;
    const uint32_t toff = 128;
    w32(buf, AMDIP_BINARY_SIGNATURE);
    w16(buf + 4, (uint32_t)bin_major);
    w16(buf + 6, 0);
    if (bin_major >= 2) w16(buf + 12, 7);
    uint8_t *t = buf + toff;
    w32(t, AMDIP_TABLE_SIGNATURE);
    w16(t + 4, (uint32_t)table_version);
    w16(t + 12, (uint32_t)dies);
    if (table_version >= 4 && addr64) t[78] = 1;
    uint32_t at = toff + 80;
    const int per = n / dies;
    for (int d = 0; d < dies; d++) {
        const int first = d * per, count = d == dies - 1 ? n - first : per;
        w16(t + 14 + d * 4, (uint32_t)d);
        w16(t + 16 + d * 4, at);
        w16(buf + at, (uint32_t)d);
        w16(buf + at + 2, (uint32_t)count);
        at += 4;
        for (int i = first; i < first + count; i++) {
            uint8_t *p = buf + at;
            w16(p, e[i].hw);
            p[2] = e[i].inst;
            p[3] = 2; /* two register bases */
            p[4] = e[i].maj;
            p[5] = e[i].min;
            p[6] = e[i].rev;
            p[7] = table_version >= 3 ? 0x13 : 0; /* variant 1, sub-revision 3 */
            const uint32_t ab = addr64 && table_version >= 4 ? 8 : 4;
            for (int b = 0; b < 2; b++) w32(p + 8 + b * ab, 0x1000u * (uint32_t)(i + 1) + (uint32_t)b);
            at += 8 + 2 * ab;
        }
    }
    const uint32_t tsize = at - toff;
    w16(t + 6, tsize);
    w16(buf + list, toff);
    w16(buf + list + 4, tsize);
    w16(buf + list + 2, sum(t, tsize));
    w16(buf + 10, at);
    w16(buf + 8, sum(buf + 10, at - 10));
    return at;
}

static AmdIpList g_list;

static void test_layouts(void) {
    static uint8_t buf[AMDIP_TMR_SIZE];
    const int n = (int)(sizeof(PHX) / sizeof(PHX[0]));
    struct { int major, tv, a64, dies; } cases[] = {{1, 3, 0, 1}, {2, 3, 0, 1}, {1, 1, 0, 1}, {2, 4, 1, 1}, {2, 4, 0, 2}, {1, 3, 0, 3}};
    for (unsigned c = 0; c < sizeof(cases) / sizeof(cases[0]); c++) {
        build(buf, cases[c].major, cases[c].tv, cases[c].a64, PHX, n, cases[c].dies);
        CHECK(amdip_parse(buf, sizeof(buf), &g_list) == AMDIP_OK);
        CHECK(g_list.count == (uint32_t)n);
        CHECK(g_list.dies == cases[c].dies);
        CHECK(g_list.table_version == cases[c].tv);
        const AmdIp *gc = amdip_find(&g_list, AMDIP_GC);
        CHECK(gc && gc->major == 11 && gc->minor == 0 && gc->revision == 1 && gc->base0 == 0x1000);
        CHECK(gc && gc->sub_revision == (cases[c].tv >= 3 ? 3 : 0));
        const AmdIp *psp = amdip_find(&g_list, AMDIP_MP0);
        CHECK(psp && psp->major == 13 && psp->revision == 4);
        const AmdIp *dcn = amdip_find(&g_list, AMDIP_DMU);
        CHECK(dcn && dcn->major == 3 && dcn->minor == 1 && dcn->revision == 4);
        CHECK(amdip_find(&g_list, 999) == 0);
        /* the second VCN instance */
        CHECK(g_list.ip[n - 1].hw_id == 12 && g_list.ip[n - 1].instance == 1);
    }
    CHECK(strcmp(amdip_name(11), "GC") == 0 && strcmp(amdip_name(255), "PSP") == 0 && amdip_name(9999) == 0);
}

static void test_corrupt(void) {
    static uint8_t buf[AMDIP_TMR_SIZE];
    const int n = (int)(sizeof(PHX) / sizeof(PHX[0]));
    uint32_t size = build(buf, 1, 3, 0, PHX, n, 1);
    buf[0] ^= 1;
    CHECK(amdip_parse(buf, sizeof(buf), &g_list) == AMDIP_ERR_SIGNATURE);
    build(buf, 1, 3, 0, PHX, n, 1);
    buf[200] ^= 0x40; /* inside the table: both checksums break */
    CHECK(amdip_parse(buf, sizeof(buf), &g_list) == AMDIP_ERR_CHECKSUM);
    build(buf, 1, 3, 0, PHX, n, 1);
    CHECK(amdip_parse(buf, size - 1, &g_list) == AMDIP_ERR_BOUNDS); /* shorter than it says */
    CHECK(amdip_parse(buf, 8, &g_list) == AMDIP_ERR_SIGNATURE);
    /* An all-zero region (no table at all) and all ones (no device). */
    memset(buf, 0, sizeof(buf));
    CHECK(amdip_parse(buf, sizeof(buf), &g_list) == AMDIP_ERR_SIGNATURE);
    memset(buf, 0xFF, sizeof(buf));
    CHECK(amdip_parse(buf, sizeof(buf), &g_list) == AMDIP_ERR_SIGNATURE);
}

/* Random mutations with the checksums fixed up afterwards, so the parser's
 * own bounds checks are what's exercised. Run under ASan (test-sanitize). */
static void test_fuzz(void) {
    static uint8_t good[AMDIP_TMR_SIZE];
    const int n = (int)(sizeof(PHX) / sizeof(PHX[0]));
    const uint32_t size = build(good, 2, 4, 1, PHX, n, 2);
    srand(17);
    int ok = 0;
    for (int round = 0; round < 20000; round++) {
        uint32_t len = (uint32_t)(rand() % 3 == 0 ? rand() % (size + 64) : size);
        uint8_t *buf = malloc(len ? len : 1);
        memcpy(buf, good, len < size ? len : size);
        if (len > size) memset(buf + size, rand() & 0xFF, len - size);
        for (int m = rand() % 6; m >= 0 && len; m--) buf[(uint32_t)rand() % len] = (uint8_t)rand();
        if (len >= 24 && rand() % 2) {
            /* keep the signature and checksums right */
            w32(buf, AMDIP_BINARY_SIGNATURE);
            const uint32_t bsize = buf[10] | (buf[11] << 8);
            const uint32_t toff = buf[16] | (buf[17] << 8), tsize = buf[20] | (buf[21] << 8);
            if (toff + tsize <= len && toff + 4 <= len) {
                w32(buf + toff, AMDIP_TABLE_SIGNATURE);
                w16(buf + 18, sum(buf + toff, tsize));
            }
            if (bsize >= 12 && bsize <= len) w16(buf + 8, sum(buf + 10, bsize - 10));
        }
        AmdIpList *l = malloc(sizeof(*l));
        if (amdip_parse(buf, len, l) == AMDIP_OK) ok++;
        CHECK(l->count <= AMDIP_MAX);
        free(l);
        free(buf);
    }
    printf("gpu: fuzz: %d of 20000 mutated tables still parsed\n", ok);
}

int main(void) {
    test_layouts();
    test_corrupt();
    test_fuzz();
    printf("gpu host tests: %d checks, %d failed\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}

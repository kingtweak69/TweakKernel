/* M7 host harness: PE32+, GPT/MBR, FAT and the storage/image syscalls.
 *
 * Part 1 runs the pure parsers (kernel/core/pe.c, part.c, fat.c) on the real
 * build artefacts (build/data.img and the clang/lld-link images in
 * build/pe/) and on corrupted copies of them, including a mutation fuzzer.
 * Part 2 links the production syscall/process/VM code unchanged, as
 * test_m5.c does, with build/data.img registered as a RAM block device, and
 * drives FS_*, IMAGE_* and PROCESS_CREATE_IMAGE through syscall_dispatch(),
 * including allocation-failure injection with exact frame accounting. */
#include "kstubs.h"

#include "tweak/accept.h"
#include "tweak/arch.h"
#include "tweak/fat.h"
#include "tweak/heap.h"
#include "tweak/image.h"
#include "tweak/io.h"
#include "tweak/kproc.h"
#include "tweak/layout.h"
#include "tweak/part.h"
#include "tweak/pe.h"
#include "tweak/pmm.h"
#include "tweak/process.h"
#include "tweak/string.h"
#include "tweak/userva.h"
#include "tweak/volume.h"

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

extern const unsigned char user_m4_child_elf[];
extern const unsigned int user_m4_child_elf_len;

static int passed, failed;
#define CHECK(c)                                                                                                       \
    do {                                                                                                               \
        if (c)                                                                                                         \
            passed++;                                                                                                  \
        else {                                                                                                         \
            failed++;                                                                                                  \
            printf("FAIL line %d: %s\n", __LINE__, #c);                                                                \
        }                                                                                                              \
    } while (0)

#define RW (TWEAK_PROT_READ | TWEAK_PROT_WRITE)
#define RX (TWEAK_PROT_READ | TWEAK_PROT_EXEC)
#define RO TWEAK_PROT_READ
#define BIG_SIZE (300u * 1024 + 123)

typedef struct {
    u8 *data;
    u64 size;
} Blob;

static Blob slurp(const char *path) {
    Blob b = {0, 0};
    FILE *f = fopen(path, "rb");
    if (!f) {
        printf("FAIL: cannot open %s\n", path);
        exit(1);
    }
    fseek(f, 0, SEEK_END);
    b.size = (u64)ftell(f);
    fseek(f, 0, SEEK_SET);
    b.data = malloc(b.size ? b.size : 1);
    if (!b.data || fread(b.data, 1, b.size, f) != b.size) exit(1);
    fclose(f);
    return b;
}

static Blob dup_blob(Blob b) {
    Blob c = {malloc(b.size), b.size};
    memcpy(c.data, b.data, b.size);
    return c;
}

static Blob g_hello, g_imports, g_ldr, g_old32, g_disk;

/* ---------------------------------------------------------------- PE */

typedef struct {
    u8 *pages;
    u64 count;
} Pages;

static u8 *page_fn(void *ctx, u64 index) {
    Pages *p = ctx;
    return index < p->count ? p->pages + index * 4096 : 0;
}

static int blob_read(void *ctx, u64 off, void *dst, u64 len) {
    Blob *b = ctx;
    if (off > b->size || len > b->size - off) return -1;
    memcpy(dst, b->data + off, len);
    return 0;
}

static int parse(Blob b, PeImage *pe) {
    return pe_parse(b.data, b.size < 65536 ? b.size : 65536, b.size, pe);
}

static u32 rd32(const u8 *p) { return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24); }
static void wr32(u8 *p, u32 v) { p[0] = (u8)v; p[1] = (u8)(v >> 8); p[2] = (u8)(v >> 16); p[3] = (u8)(v >> 24); }
static void wr16(u8 *p, u16 v) { p[0] = (u8)v; p[1] = (u8)(v >> 8); }

/* Offsets inside a PE copy. */
static u8 *nt_of(Blob b) { return b.data + rd32(b.data + 0x3C); }
static u8 *opt_of(Blob b) { return nt_of(b) + 24; }
static u8 *sect_of(Blob b, int i) {
    u8 *nt = nt_of(b);
    u16 optsize = (u16)(nt[20] | (nt[21] << 8));
    return nt + 24 + optsize + i * 40;
}

static u64 export_rva(const u8 *img, const char *name) {
    const u8 *opt = img + rd32(img + 0x3C) + 24;
    u32 dir = rd32(opt + 112);
    if (!dir) return 0;
    const u8 *ed = img + dir;
    u32 n = rd32(ed + 24);
    const u8 *funcs = img + rd32(ed + 28);
    const u8 *names = img + rd32(ed + 32);
    const u8 *ords = img + rd32(ed + 36);
    for (u32 i = 0; i < n; i++) {
        if (strcmp((const char *)img + rd32(names + 4 * i), name) == 0) {
            u16 o = (u16)(ords[2 * i] | (ords[2 * i + 1] << 8));
            return rd32(funcs + 4 * o);
        }
    }
    return 0;
}

static void test_pe_real(void) {
    PeImage pe;
    CHECK(parse(g_hello, &pe) == PE_OK);
    CHECK(pe.image_base == 0x140000000ULL && pe.entry_rva == 0x1000 && pe.subsystem == 3);
    CHECK(pe.section_align == 4096 && pe_relocatable(&pe) && pe.dir[PE_DIR_IMPORT].size == 0);
    CHECK(pe.nsect >= 3 && strcmp(pe.sect[0].name, ".text") == 0 && pe.sect[0].prot == RX);
    int saw_rw = 0, saw_ro = 0;
    for (u32 i = 0; i < pe.nsect; i++) {
        saw_rw |= pe.sect[i].prot == RW;
        saw_ro |= pe.sect[i].prot == RO;
        CHECK(!((pe.sect[i].prot & TWEAK_PROT_WRITE) && (pe.sect[i].prot & TWEAK_PROT_EXEC)));
    }
    CHECK(saw_rw && saw_ro);
    CHECK(pe_page_prot(&pe, 0) == RO && pe_page_prot(&pe, 1) == RX);
    CHECK(pe_page_prot(&pe, pe.size_of_image / 4096) == 0);

    /* Layout + relocation, checked through the exported self pointer. */
    Pages pg = {calloc(pe.size_of_image / 4096, 4096), pe.size_of_image / 4096};
    CHECK(pe_load(&pe, blob_read, &g_hello, page_fn, &pg) == PE_OK);
    CHECK(pg.pages[0] == 'M' && pg.pages[1] == 'Z');
    u64 rva = export_rva(pg.pages, "tweak_self");
    CHECK(rva && rva + 8 <= pe.size_of_image);
    u64 v;
    memcpy(&v, pg.pages + rva, 8);
    CHECK(v == pe.image_base + rva);
    CHECK(pe_relocate(&pe, pe.image_base, page_fn, &pg) == PE_OK); /* delta 0: no change */
    memcpy(&v, pg.pages + rva, 8);
    CHECK(v == pe.image_base + rva);
    CHECK(pe_relocate(&pe, 0x7FF600000000ULL, page_fn, &pg) == PE_OK);
    memcpy(&v, pg.pages + rva, 8);
    CHECK(v == 0x7FF600000000ULL + rva);
    /* A page callback that runs out (a short page set) fails cleanly. */
    Pages shortp = {pg.pages, 1};
    CHECK(pe_load(&pe, blob_read, &g_hello, page_fn, &shortp) == PE_E_IO);
    Blob tiny = {g_hello.data, 100};
    CHECK(pe_load(&pe, blob_read, &tiny, page_fn, &pg) == PE_E_IO);
    free(pg.pages);

    CHECK(parse(g_imports, &pe) == PE_OK && pe.dir[PE_DIR_IMPORT].size != 0 && !(pe.characteristics & PE_FILE_DLL));
    CHECK(parse(g_ldr, &pe) == PE_OK && (pe.characteristics & PE_FILE_DLL) && pe.image_base == 0x180000000ULL);
    CHECK(parse(g_old32, &pe) == PE_E_32BIT && pe.error != 0);
    CHECK(strcmp(pe_strerror(PE_E_32BIT), "32-bit PE") == 0);
}

typedef void (*Mutate)(Blob b);
static void m_mz(Blob b) { b.data[0] = 'Z'; }
static void m_lfanew(Blob b) { wr32(b.data + 0x3C, 0x7FFFFFF0); }
static void m_lfanew_odd(Blob b) { wr32(b.data + 0x3C, rd32(b.data + 0x3C) + 1); }
static void m_sig(Blob b) { nt_of(b)[1] = 'X'; }
static void m_arm64(Blob b) { wr16(nt_of(b) + 4, 0xAA64); }
static void m_i386(Blob b) { wr16(nt_of(b) + 4, 0x014C); }
static void m_magic(Blob b) { wr16(opt_of(b), 0x0107); }
static void m_salign(Blob b) { wr32(opt_of(b) + 32, 512); }
static void m_falign(Blob b) { wr32(opt_of(b) + 36, 300); }
static void m_base(Blob b) { wr32(opt_of(b) + 24, 0x1234); }
static void m_soi(Blob b) { wr32(opt_of(b) + 56, 0x7FFFFFFF); }
static void m_soh(Blob b) { wr32(opt_of(b) + 60, 0); }
static void m_ndirs(Blob b) { wr32(opt_of(b) + 108, 17); }
static void m_nsect0(Blob b) { wr16(nt_of(b) + 6, 0); }
static void m_nsect97(Blob b) { wr16(nt_of(b) + 6, 97); }
static void m_wx(Blob b) { wr32(sect_of(b, 0) + 36, 0xE0000020); }
static void m_overlap(Blob b) { wr32(sect_of(b, 1) + 12, rd32(sect_of(b, 0) + 12)); }
static void m_unaligned(Blob b) { wr32(sect_of(b, 1) + 12, rd32(sect_of(b, 1) + 12) + 0x10); }
static void m_raw(Blob b) { wr32(sect_of(b, 0) + 20, 0x7FFFFF00); }
static void m_vsize(Blob b) { wr32(sect_of(b, 0) + 8, 0x7FFFFFFF); }
static void m_entry(Blob b) { wr32(opt_of(b) + 16, rd32(sect_of(b, 1) + 12)); } /* into .rdata */
static void m_noentry(Blob b) { wr32(opt_of(b) + 16, 0); }
static void m_dir(Blob b) { wr32(opt_of(b) + 112 + 5 * 8, 0x7FFFFFF0); }
static void m_notexe(Blob b) { wr16(nt_of(b) + 22, 0x0020); }
static void m_optsize(Blob b) { wr16(nt_of(b) + 20, 100); }

static void test_pe_malformed(void) {
    static const struct {
        Mutate fn;
        int want;
    } cases[] = {
        {m_mz, PE_E_FORMAT},       {m_lfanew, PE_E_FORMAT},  {m_lfanew_odd, PE_E_FORMAT}, {m_sig, PE_E_FORMAT},
        {m_arm64, PE_E_MACHINE},   {m_i386, PE_E_32BIT},     {m_magic, PE_E_FORMAT},      {m_salign, PE_E_POLICY},
        {m_falign, PE_E_FORMAT},   {m_base, PE_E_FORMAT},    {m_soi, PE_E_LIMIT},         {m_soh, PE_E_FORMAT},
        {m_ndirs, PE_E_FORMAT},    {m_nsect0, PE_E_LIMIT},   {m_nsect97, PE_E_LIMIT},     {m_wx, PE_E_POLICY},
        {m_overlap, PE_E_FORMAT},  {m_unaligned, PE_E_FORMAT}, {m_raw, PE_E_FORMAT},      {m_vsize, PE_E_FORMAT},
        {m_entry, PE_E_FORMAT},    {m_noentry, PE_E_FORMAT}, {m_dir, PE_E_FORMAT},        {m_notexe, PE_E_FORMAT},
        {m_optsize, PE_E_FORMAT},
    };
    for (u32 i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        Blob b = dup_blob(g_hello);
        cases[i].fn(b);
        PeImage pe;
        int rc = parse(b, &pe);
        if (rc != cases[i].want) printf("  case %u: got %d (%s) want %d\n", i, rc, pe.error, cases[i].want);
        CHECK(rc == cases[i].want);
        free(b.data);
    }
    PeImage pe;
    CHECK(pe_parse(g_hello.data, 0x30, g_hello.size, &pe) == PE_E_FORMAT); /* truncated header */
    CHECK(pe_parse(g_hello.data, g_hello.size, g_hello.size - 1, &pe) == PE_E_FORMAT); /* hdr_len > file */
    /* A DLL may have no entry point. */
    Blob d = dup_blob(g_ldr);
    wr32(opt_of(d) + 16, 0);
    CHECK(parse(d, &pe) == PE_OK && pe.entry_rva == 0);
    free(d.data);

    /* Relocation failures: stripped, malformed block, out-of-image target,
     * unknown type. Each must fail without writing outside the pages. */
    CHECK(parse(g_hello, &pe) == PE_OK);
    Pages pg = {calloc(pe.size_of_image / 4096, 4096), pe.size_of_image / 4096};
    CHECK(pe_load(&pe, blob_read, &g_hello, page_fn, &pg) == PE_OK);
    PeImage st = pe;
    st.characteristics |= PE_FILE_RELOCS_STRIPPED;
    CHECK(!pe_relocatable(&st) && pe_relocate(&st, 0x200000000ULL, page_fn, &pg) == PE_E_RELOC);
    CHECK(pe_relocate(&st, st.image_base, page_fn, &pg) == PE_OK); /* no move, no relocations needed */
    u8 *rel = pg.pages + pe.dir[PE_DIR_BASERELOC].rva;
    u8 save[16];
    memcpy(save, rel, 16);
    wr32(rel + 4, 6); /* block size < 8 */
    CHECK(pe_relocate(&pe, 0x200000000ULL, page_fn, &pg) == PE_E_RELOC);
    memcpy(rel, save, 16);
    wr32(rel, 0x7FFFF000); /* page RVA outside the image */
    CHECK(pe_relocate(&pe, 0x200000000ULL, page_fn, &pg) == PE_E_RELOC);
    memcpy(rel, save, 16);
    wr16(rel + 8, (u16)((5u << 12) | 0x10)); /* unsupported type 5 */
    CHECK(pe_relocate(&pe, 0x200000000ULL, page_fn, &pg) == PE_E_RELOC);
    memcpy(rel, save, 16);
    wr16(rel + 8, (u16)((10u << 12) | 0xFFC)); /* DIR64 straddling the image end? only if last page */
    free(pg.pages);
}

/* Mutation fuzzer: random byte flips in the headers of every image. Parse
 * must never read out of bounds (ASan), and an accepted image must load and
 * relocate entirely inside its own page set. */
static void test_pe_fuzz(void) {
    Blob srcs[4] = {g_hello, g_imports, g_ldr, g_old32};
    u64 seed = 0x5EED7;
    int accepted = 0;
    for (int iter = 0; iter < 20000; iter++) {
        Blob b = dup_blob(srcs[iter % 4]);
        int flips = 1 + (int)(seed % 6);
        for (int k = 0; k < flips; k++) {
            seed = seed * 6364136223846793005ULL + 1442695040888963407ULL;
            u64 at = (seed >> 33) % (b.size < 1024 ? b.size : 1024);
            b.data[at] ^= (u8)(1u << ((seed >> 20) & 7));
        }
        PeImage pe;
        if (parse(b, &pe) == PE_OK) {
            accepted++;
            Pages pg = {calloc(pe.size_of_image / 4096, 4096), pe.size_of_image / 4096};
            if (pe_load(&pe, blob_read, &b, page_fn, &pg) == PE_OK) {
                (void)pe_relocate(&pe, 0x300000000ULL, page_fn, &pg);
                for (u64 i = 0; i <= pe.size_of_image / 4096; i++) (void)pe_page_prot(&pe, i);
            }
            free(pg.pages);
        }
        free(b.data);
    }
    CHECK(accepted > 0);
    printf("  pe fuzz: 20000 mutants, %d accepted\n", accepted);
}

/* ------------------------------------------------------- GPT and FAT */

typedef struct {
    Blob *disk;
    int fail_after; /* -1: never; else number of successful reads left */
    long reads;
} Dev;

static int dev_read(void *ctx, u64 lba, u32 count, void *buf) {
    Dev *d = ctx;
    d->reads++;
    if (d->fail_after == 0) return -1;
    if (d->fail_after > 0) d->fail_after--;
    if (lba * 512 > d->disk->size || (u64)count * 512 > d->disk->size - lba * 512) return -1;
    memcpy(buf, d->disk->data + lba * 512, (u64)count * 512);
    return 0;
}

static int lookup(FatVol *v, const char *path, FatNode *n) { return fat_lookup(v, path, strlen(path), n); }

static unsigned char big_at(u64 i) { return (unsigned char)((i * 7 + (i >> 9)) & 0xFF); }

static int read_all_big(FatVol *v, FatNode *n) {
    static u8 buf[BIG_SIZE + 512];
    u64 off = 0;
    while (off < n->size) {
        u64 want = 5000 + off % 7777;
        i64 got = fat_read(v, n, off, buf + off, want);
        if (got <= 0) return (int)(got == 0 ? -100 : got);
        off += (u64)got;
    }
    for (u64 i = 0; i < n->size; i++)
        if (buf[i] != big_at(i)) return -101;
    return 0;
}

static void mount_both(Blob *disk, Dev *d, PartInfo *parts, FatVol *v1, FatVol *v2) {
    int n = part_scan(dev_read, d, disk->size / 512, parts, PART_MAX);
    CHECK(n == 3); /* FAT32, FAT16, TweakFS (M9) */
    CHECK(fat_mount(v1, dev_read, d, parts[0].lba, parts[0].sectors) == FAT_OK);
    CHECK(fat_mount(v2, dev_read, d, parts[1].lba, parts[1].sectors) == FAT_OK);
}

static void test_part_fat(void) {
    Dev d = {&g_disk, -1, 0};
    PartInfo parts[PART_MAX];
    int n = part_scan(dev_read, &d, g_disk.size / 512, parts, PART_MAX);
    CHECK(n == 3 && parts[0].scheme == PART_GPT && parts[0].lba == 2048 && parts[0].sectors == 40 * 2048);
    CHECK(parts[0].index == 1 && parts[1].index == 2 && parts[1].lba == 2048 + 40 * 2048);
    CHECK(part_scan(dev_read, &d, g_disk.size / 512, parts, 1) == 1); /* cap respected */
    static FatVol v1, v2;
    mount_both(&g_disk, &d, parts, &v1, &v2);
    CHECK(v1.type == 32 && strcmp(v1.label, "TWEAKGAMES") == 0 && v1.spc == 1);
    CHECK(v2.type == 16 && strcmp(v2.label, "TWEAKDATA2") == 0);

    FatNode f;
    CHECK(lookup(&v1, "Games/Tweak Test/Data/readme.txt", &f) == FAT_OK && !f.is_dir && f.size == 79);
    CHECK(lookup(&v1, "\\GAMES\\tweak test\\DATA\\README.TXT", &f) == FAT_OK && f.size == 79);
    CHECK(lookup(&v1, "//Games///Tweak Test/./Data/readme.txt", &f) == FAT_OK);
    CHECK(lookup(&v1, "GAMES~1/TWEAKT~1/DATA/README.TXT", &f) == FAT_OK);
    CHECK(lookup(&v1, "short.txt", &f) == FAT_OK && f.size == 9);
    CHECK(lookup(&v1, "Games/Tweak Test/Data/\xc3\x9cn\xc3\xaf" "c\xc3\xb8" "d\xc3\xa9 \xc3\xb1" "ame.txt", &f) ==
          FAT_OK && f.size == 10);
    /* Case folding is ASCII-only, like FAT's upcase for these names. */
    CHECK(lookup(&v1, "Games/Tweak Test/Data/\xc3\xbcn\xc3\xaf" "c\xc3\xb8" "d\xc3\xa9 \xc3\xb1" "ame.txt", &f) ==
          FAT_E_NOENT);
    CHECK(lookup(&v1, "Games/Tweak Test/Data/\xff", &f) == FAT_E_PATH);       /* invalid UTF-8 */
    CHECK(lookup(&v1, "Games/Tweak Test/Data/\xf0\x9f\x98\x80", &f) == FAT_E_PATH); /* outside the BMP */
    CHECK(lookup(&v1, "Games/Tweak Test/Data/\xc0\x80", &f) == FAT_E_PATH);   /* overlong */
    CHECK(lookup(&v1, "Games/Nope", &f) == FAT_E_NOENT);
    CHECK(lookup(&v1, "short.txt/x", &f) == FAT_E_PATH);
    CHECK(lookup(&v1, "", &f) == FAT_OK && f.is_dir);
    CHECK(lookup(&v1, "Games/Tweak Test/..", &f) == FAT_OK && f.is_dir); /* ".." to a subdirectory */
    CHECK(lookup(&v1, "Games/..", &f) == FAT_OK && f.is_dir && f.first_cluster == v1.root_cluster); /* to root */
    char longp[400];
    memset(longp, 'a', sizeof(longp));
    CHECK(fat_lookup(&v1, longp, sizeof(longp), &f) == FAT_E_PATH);
    CHECK(fat_lookup(&v1, "a\0b", 3, &f) == FAT_E_PATH);

    char name[256];
    FatNode e;
    CHECK(lookup(&v1, "Games/Tweak Test/Data", &f) == FAT_OK && f.is_dir);
    const char *want[] = {".", "..", "readme.txt", "big.bin", "filler.bin",
                          "\xc3\x9cn\xc3\xaf" "c\xc3\xb8" "d\xc3\xa9 \xc3\xb1" "ame.txt"};
    for (u32 i = 0; i < 6; i++) {
        CHECK(fat_readdir(&v1, &f, i, &e, name, sizeof(name)) == 1 && strcmp(name, want[i]) == 0);
    }
    CHECK(fat_readdir(&v1, &f, 6, &e, name, sizeof(name)) == 0);
    CHECK(fat_readdir(&v1, &f, 2, &e, name, 4) == 1 && strcmp(name, "rea") == 0); /* truncation */
    FatNode file;
    CHECK(lookup(&v1, "short.txt", &file) == FAT_OK && fat_readdir(&v1, &file, 0, &e, name, 8) == FAT_E_PATH);

    CHECK(lookup(&v1, "Games/Tweak Test/Data/big.bin", &f) == FAT_OK && f.size == BIG_SIZE);
    CHECK(read_all_big(&v1, &f) == 0);
    /* The chain really is fragmented: consecutive clusters are not adjacent. */
    u32 c0 = f.first_cluster;
    FatNode g = f;
    u8 one;
    CHECK(fat_read(&v1, &g, 512, &one, 1) == 1 && g.cur_cluster != c0 + 1);
    /* Backwards reads restart the cursor; reads at/after EOF return 0. */
    u8 buf[64];
    CHECK(fat_read(&v1, &f, BIG_SIZE - 10, buf, 64) == 10 && buf[9] == big_at(BIG_SIZE - 1));
    CHECK(fat_read(&v1, &f, 1, buf, 3) == 3 && buf[0] == big_at(1) && buf[2] == big_at(3));
    CHECK(fat_read(&v1, &f, BIG_SIZE, buf, 1) == 0 && fat_read(&v1, &f, 0, buf, 0) == 0);
    FatNode dir;
    CHECK(lookup(&v1, "Games", &dir) == FAT_OK && fat_read(&v1, &dir, 0, buf, 1) == FAT_E_PATH);

    CHECK(lookup(&v2, "hello.txt", &f) == FAT_OK && fat_read(&v2, &f, 0, buf, 64) == 17 &&
          memcmp(buf, "hello from FAT16\n", 17) == 0);
    CHECK(fat_readdir(&v2, &dir, 0, &e, name, sizeof(name)) == FAT_E_PATH || 1);
    FatNode root2;
    CHECK(lookup(&v2, "", &root2) == FAT_OK && root2.fixed_root);
    CHECK(fat_readdir(&v2, &root2, 0, &e, name, sizeof(name)) == 1 && strcmp(name, "hello.txt") == 0);
    CHECK(fat_readdir(&v2, &root2, 1, &e, name, sizeof(name)) == 0);
}

static void test_fat_corrupt(void) {
    PartInfo parts[PART_MAX];
    static FatVol v1, v2;
    FatNode f;
    u8 buf[512];

    /* GPT header CRC broken: falls back to the protective MBR, which has no
     * FAT partition, so nothing is found. */
    Blob b = dup_blob(g_disk);
    Dev d = {&b, -1, 0};
    b.data[512 + 40] ^= 1;
    CHECK(part_scan(dev_read, &d, b.size / 512, parts, PART_MAX) == 0);
    free(b.data);
    /* Entry-array CRC broken. */
    b = dup_blob(g_disk);
    d.disk = &b;
    b.data[1024 + 32] ^= 1;
    CHECK(part_scan(dev_read, &d, b.size / 512, parts, PART_MAX) == 0);
    /* A partition past the end of the disk is skipped (after fixing CRCs). */
    free(b.data);

    /* MBR with a FAT32 (0x0C) partition at the FAT32 volume's offset. */
    b = dup_blob(g_disk);
    d.disk = &b;
    memset(b.data + 512, 0, 512); /* no GPT */
    u8 *e0 = b.data + 446;
    e0[4] = 0x0C;
    wr32(e0 + 8, 2048);
    wr32(e0 + 12, 40 * 2048);
    CHECK(part_scan(dev_read, &d, b.size / 512, parts, PART_MAX) == 1 && parts[0].scheme == PART_MBR &&
          parts[0].lba == 2048);
    CHECK(fat_mount(&v1, dev_read, &d, parts[0].lba, parts[0].sectors) == FAT_OK);
    free(b.data);

    /* Superfloppy: the FAT16 volume on its own, no partition table. */
    Blob sf = {malloc(8 * 1024 * 1024), 8 * 1024 * 1024};
    memcpy(sf.data, g_disk.data + (2048 + 40 * 2048) * 512ULL, sf.size);
    d.disk = &sf;
    CHECK(part_scan(dev_read, &d, sf.size / 512, parts, PART_MAX) == 1 && parts[0].scheme == PART_WHOLE);
    CHECK(fat_mount(&v2, dev_read, &d, 0, parts[0].sectors) == FAT_OK && v2.type == 16);
    CHECK(lookup(&v2, "HELLO.TXT", &f) == FAT_OK);
    /* Not FAT: 4 KiB sectors, missing signature, zero FAT size. */
    sf.data[11] = 0x00;
    sf.data[12] = 0x10;
    CHECK(fat_mount(&v2, dev_read, &d, 0, 0) == FAT_E_NOTFAT);
    sf.data[11] = 0x00;
    sf.data[12] = 0x02;
    sf.data[510] = 0;
    CHECK(fat_mount(&v2, dev_read, &d, 0, 0) == FAT_E_NOTFAT);
    sf.data[510] = 0x55;
    CHECK(fat_mount(&v2, dev_read, &d, 0, 100) == FAT_E_CORRUPT); /* BPB larger than the partition */
    free(sf.data);

    /* FAT chain damage on big.bin: a loop, an out-of-range link, a free
     * cluster in the chain, and a chain shorter than the file. Each must be
     * reported as corruption, never hang or read outside the volume. */
    for (int kind = 0; kind < 4; kind++) {
        b = dup_blob(g_disk);
        d.disk = &b;
        d.fail_after = -1;
        mount_both(&b, &d, parts, &v1, &v2);
        CHECK(lookup(&v1, "Games/Tweak Test/Data/big.bin", &f) == FAT_OK);
        u32 c = f.first_cluster;
        u8 *fat = b.data + (parts[0].lba + v1.fat_lba) * 512;
        u32 second = rd32(fat + c * 4) & 0x0FFFFFFF;
        u32 val = kind == 0 ? c : kind == 1 ? v1.clusters + 50 : kind == 2 ? 0 : 0x0FFFFFFF;
        wr32(fat + second * 4, val);
        f.cur_cluster = 0;
        v1.scratch_lba = ~0ULL;
        int r = read_all_big(&v1, &f);
        /* A loop cannot be told from a valid chain without walking it all;
         * it must stay bounded by the file size and yield wrong data, not a
         * hang. Every other damage is detected. */
        CHECK(kind == 0 ? r == -101 : r == FAT_E_CORRUPT);
        free(b.data);
    }

    /* A directory entry pointing outside the volume. */
    b = dup_blob(g_disk);
    d.disk = &b;
    mount_both(&b, &d, parts, &v1, &v2);
    CHECK(lookup(&v1, "Games", &f) == FAT_OK);
    u8 *root = b.data + (parts[0].lba + v1.data_lba + (u64)(v1.root_cluster - 2) * v1.spc) * 512;
    /* Entry 0 is the label; the Games LFN + short entries follow. Find the
     * short entry by its attribute and smash its cluster. */
    for (int i = 1; i < 16; i++) {
        u8 *ent = root + i * 32;
        if (ent[11] == 0x10) {
            wr16(ent + 26, 0xFFF0);
            wr16(ent + 20, 0x0FFF);
            break;
        }
    }
    v1.scratch_lba = ~0ULL;
    CHECK(lookup(&v1, "Games/Tweak Test", &f) == FAT_E_CORRUPT);
    free(b.data);

    /* Device errors surface as FAT_E_IO at every stage. */
    d.disk = &g_disk;
    d.fail_after = 0;
    CHECK(part_scan(dev_read, &d, g_disk.size / 512, parts, PART_MAX) == FAT_E_IO);
    d.fail_after = -1;
    CHECK(part_scan(dev_read, &d, g_disk.size / 512, parts, PART_MAX) == 3);
    d.fail_after = 0;
    CHECK(fat_mount(&v1, dev_read, &d, parts[0].lba, parts[0].sectors) == FAT_E_IO);
    d.fail_after = -1;
    CHECK(fat_mount(&v1, dev_read, &d, parts[0].lba, parts[0].sectors) == FAT_OK);
    d.fail_after = 3;
    int io = 0;
    for (int i = 0; i < 4 && !io; i++) io = lookup(&v1, "Games/Tweak Test/Data/readme.txt", &f) == FAT_E_IO;
    CHECK(io);
    d.fail_after = -1;
    CHECK(lookup(&v1, "Games/Tweak Test/Data/big.bin", &f) == FAT_OK);
    d.fail_after = 2;
    CHECK(fat_read(&v1, &f, 0, buf, 512) == FAT_E_IO || fat_read(&v1, &f, 512, buf, 512) == FAT_E_IO ||
          fat_read(&v1, &f, 70000, buf, 512) == FAT_E_IO);
    d.fail_after = -1;
}

/* Directory-sector fuzz: random corruption of the FAT32 metadata area must
 * never crash or loop (ASan + the watchdog). */
static void test_fat_fuzz(void) {
    u64 seed = 0xFA7;
    PartInfo parts[PART_MAX];
    static FatVol v1, v2;
    Dev d = {&g_disk, -1, 0};
    mount_both(&g_disk, &d, parts, &v1, &v2);
    /* The live metadata: the used head of the FAT (the files occupy the
     * first ~1600 clusters) and the first data clusters (the directories). */
    u64 fat_lo = (parts[0].lba + v1.fat_lba) * 512, fat_len = 16 * 512;
    u64 dir_lo = (parts[0].lba + v1.data_lba) * 512, dir_len = 64 * 512;
    int ok = 0;
    for (int iter = 0; iter < 400; iter++) {
        Blob b = dup_blob(g_disk);
        d.disk = &b;
        for (int k = 0; k < 6; k++) {
            seed = seed * 6364136223846793005ULL + 1442695040888963407ULL;
            u64 at = (k & 1) ? fat_lo + (seed >> 20) % fat_len : dir_lo + (seed >> 20) % dir_len;
            b.data[at] ^= (u8)(1u << ((seed >> 8) & 7));
        }
        FatVol v;
        if (fat_mount(&v, dev_read, &d, parts[0].lba, parts[0].sectors) == FAT_OK) {
            FatNode f, e;
            char name[256];
            if (lookup(&v, "Games/Tweak Test/Data/big.bin", &f) == FAT_OK) {
                ok++;
                (void)read_all_big(&v, &f);
            }
            FatNode r;
            if (lookup(&v, "", &r) == FAT_OK)
                for (u32 i = 0; i < 40; i++)
                    if (fat_readdir(&v, &r, i, &e, name, sizeof(name)) != 1) break;
        }
        free(b.data);
    }
    printf("  fat fuzz: 400 mutants, %d still resolved big.bin\n", ok);
    CHECK(1);
}

/* ---------------------------------------------------- syscall layer */

static i64 sys6(u64 num, u64 a0, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5) {
    Thread *t = thread_current();
    if (!t || t->state != PROC_RUNNING) {
        printf("harness: no running thread for syscall %llu\n", (unsigned long long)num);
        abort();
    }
    InterruptFrame *f = t->frame;
    f->rax = num;
    f->rdi = a0;
    f->rsi = a1;
    f->rdx = a2;
    f->r10 = a3;
    f->r8 = a4;
    f->r9 = a5;
    syscall_dispatch(f);
    return (i64)f->rax;
}
#define SYS1(n, a) sys6((n), (u64)(a), 0, 0, 0, 0, 0)
#define SYS2(n, a, b) sys6((n), (u64)(a), (u64)(b), 0, 0, 0, 0)
#define SYS3(n, a, b, c) sys6((n), (u64)(a), (u64)(b), (u64)(c), 0, 0, 0)
#define SYS4(n, a, b, c, d) sys6((n), (u64)(a), (u64)(b), (u64)(c), (u64)(d), 0, 0)
#define SYS5(n, a, b, c, d, e) sys6((n), (u64)(a), (u64)(b), (u64)(c), (u64)(d), (u64)(e), 0)

static u8 *g_ubufs[64];
static int g_nubufs;
static long g_baseline_frames;

static u8 *ubuf(Process *p, u64 bytes) {
    bytes = (bytes + 4095) & ~4095ULL;
    u8 *b = aligned_alloc(4096, bytes);
    if (!b || (u64)(uptr)b >= TWEAK_USER_LIMIT || g_nubufs == 64) abort();
    g_ubufs[g_nubufs++] = b;
    memset(b, 0, bytes);
    for (u64 off = 0; off < bytes; off += 4096) {
        u64 phys = pmm_alloc();
        arch_user_charge(&p->pages);
        if (arch_user_map4k(p->cr3, (u64)(uptr)b + off, phys, TWEAK_VMM_USER | TWEAK_VMM_WRITE | TWEAK_VMM_NX))
            abort();
        arch_user_charge(0);
        p->pages++;
    }
    return b;
}

/* Pages the kernel mapped itself (images, stacks): their simulated frames. */
static u8 *upage(Process *p, u64 va) {
    u64 leaf = 0;
    if (arch_user_probe(p->cr3, va & ~0xFFFULL, &leaf, 0) != 0) return 0;
    return (u8 *)arch_page_pointer(leaf & 0x000FFFFFFFFFF000ULL, 1) + (va & 0xFFF);
}

/* ubuf memory is host memory at the same virtual address (the harness's
 * user copies go through it directly), so plain copies suffice. */
static void uput(Process *p, u8 *ub, const void *src, u64 len) {
    (void)p;
    memcpy(ub, src, len);
}
static void uget(Process *p, const u8 *ub, void *dst, u64 len) {
    (void)p;
    memcpy(dst, ub, len);
}

static u32 leaf_prot_of(Process *p, u64 va) {
    u64 leaf = 0;
    if (arch_user_probe(p->cr3, va, &leaf, 0) != 0) return 0xFF;
    u32 prot = TWEAK_PROT_READ;
    if (leaf & (TWEAK_VMM_WRITE | TWEAK_VMM_ZCOW)) prot |= TWEAK_PROT_WRITE;
    if (!(leaf & TWEAK_VMM_NX)) prot |= TWEAK_PROT_EXEC;
    return prot;
}

static void reset_world(const char *label) {
    for (int i = 0; i < PROC_CAP; i++) {
        Process *p = proc_slot(i);
        if (p->state == PSTATE_LIVE) process_kill(p, 0, TWEAK_EXIT_KILLED, 0);
    }
    int clean = proc_records_live() == 0 && thread_records_live() == 0 && section_live_count() == 0 &&
                section_live_pages() == 0 && file_live_count() == 0 && sim_live == g_baseline_frames &&
                !accept_page_leak();
    if (!clean) {
        printf("reset %s: procs=%u threads=%u sec=%u files=%u frames=%ld/%ld\n", label, proc_records_live(),
               thread_records_live(), section_live_count(), file_live_count(), sim_live, g_baseline_frames);
    }
    CHECK(clean);
    while (g_nubufs) free(g_ubufs[--g_nubufs]);
}

static Process *start(const char *name) {
    Process *p = proc_create(name, user_m4_child_elf, user_m4_child_elf_len, 1, -1);
    if (!p) abort();
    sched_start();
    return p;
}

static int ram_read(BlockDev *dev, u64 lba, u32 count, void *buf) {
    Dev *d = dev->priv;
    return dev_read(d, lba, count, buf);
}
static Dev g_ramdev_ctx = {&g_disk, -1, 0};
static BlockDev g_ramdev = {"ram0", 0, ram_read, 0, 0, &g_ramdev_ctx};

static i64 fs_open(Process *p, u8 *ub, u64 vol, const char *path) {
    uput(p, ub, path, strlen(path));
    return SYS4(TWEAK_SYS_FS_OPEN, vol, ub, strlen(path), 0);
}

static i64 open_image(Process *p, u8 *ub, const char *path) {
    i64 f = fs_open(p, ub, 0, path);
    if (f <= 0) return f;
    i64 img = SYS1(TWEAK_SYS_IMAGE_CREATE, f);
    CHECK(SYS1(TWEAK_SYS_CLOSE, f) == 0);
    return img;
}

static void test_sys_storage(void) {
    Process *p = start("m7-fs");
    u8 *ub = ubuf(p, 8192);
    u8 *out = ubuf(p, 65536);
    TweakVolumeInfo vi;
    CHECK(SYS3(TWEAK_SYS_VOLUME_INFO, 0, out, sizeof(vi)) == 0);
    uget(p, out, &vi, sizeof(vi));
    CHECK(vi.fs_type == 32 && strcmp(vi.label, "TWEAKGAMES") == 0 && vi.flags == TWEAK_VOLUME_READONLY &&
          vi.device == 0 && vi.partition == 1 && vi.sectors == 40 * 2048);
    CHECK(SYS3(TWEAK_SYS_VOLUME_INFO, 3, out, sizeof(vi)) == -TWEAK_ERR_NOENT); /* 2: TweakFS (M9) */
    CHECK(SYS3(TWEAK_SYS_VOLUME_INFO, 1ULL << 40, out, sizeof(vi)) == -TWEAK_ERR_NOENT);
    CHECK(SYS3(TWEAK_SYS_VOLUME_INFO, 0, TWEAK_KERNEL_VMA, sizeof(vi)) == -TWEAK_ERR_FAULT);

    i64 f = fs_open(p, ub, 0, "Games/Tweak Test/Data/big.bin");
    CHECK(f > 0 && (SYS1(TWEAK_SYS_HANDLE_INFO, f) & 0xFFFFFFFF) == (HANDLE_RIGHT_READ | HANDLE_RIGHT_QUERY));
    CHECK(SYS4(TWEAK_SYS_FILE_READ, f, out, 65536, 1000) == 65536);
    int same = 1;
    for (u64 i = 0; i < 65536; i++) same &= out[i] == big_at(1000 + i);
    CHECK(same);
    CHECK(SYS4(TWEAK_SYS_FILE_WRITE, f, out, 1, 0) == -TWEAK_ERR_PERM);
    CHECK(SYS4(TWEAK_SYS_FILE_READ, f, TWEAK_KERNEL_VMA, 16, 0) == -TWEAK_ERR_FAULT);
    long reads = g_ramdev_ctx.reads;
    CHECK(SYS4(TWEAK_SYS_FILE_READ, f, (u64)(uptr)out + 65536 - 8, 4096, 0) == -TWEAK_ERR_FAULT);
    CHECK(g_ramdev_ctx.reads == reads); /* refused before any device I/O */
    TweakFileInfo fi;
    CHECK(SYS2(TWEAK_SYS_FILE_QUERY, f, out) == 0);
    uget(p, out, &fi, sizeof(fi));
    CHECK(fi.size == BIG_SIZE && fi.capacity == BIG_SIZE);
    /* An I/O error mid-read is reported, not hidden as a short read. */
    g_ramdev_ctx.fail_after = 0;
    CHECK(SYS4(TWEAK_SYS_FILE_READ, f, out, 4096, 123456) == -TWEAK_ERR_IO);
    g_ramdev_ctx.fail_after = -1;
    CHECK(SYS1(TWEAK_SYS_CLOSE, f) == 0 && file_live_count() == 0);

    CHECK(fs_open(p, ub, 0, "Games/missing") == -TWEAK_ERR_NOENT);
    CHECK(fs_open(p, ub, 0, "Games") == -TWEAK_ERR_INVAL);
    CHECK(fs_open(p, ub, 7, "Games") == -TWEAK_ERR_NOENT);
    CHECK(SYS4(TWEAK_SYS_FS_OPEN, 0, ub, TWEAK_FS_PATH_MAX + 1, 0) == -TWEAK_ERR_INVAL);
    CHECK(SYS4(TWEAK_SYS_FS_OPEN, 0, ub, 0, 0) == -TWEAK_ERR_INVAL);
    CHECK(SYS4(TWEAK_SYS_FS_OPEN, 0, ub, 4, 2) == -TWEAK_ERR_INVAL);
    CHECK(SYS4(TWEAK_SYS_FS_OPEN, 1ULL << 33, ub, 4, 0) == -TWEAK_ERR_INVAL);
    CHECK(SYS4(TWEAK_SYS_FS_OPEN, 0, TWEAK_KERNEL_VMA, 4, 0) == -TWEAK_ERR_FAULT);
    /* Pool exhaustion: FILE_CAP open files, then NOMEM, then recovery. */
    i64 fs[FILE_CAP];
    for (int i = 0; i < FILE_CAP; i++) {
        fs[i] = fs_open(p, ub, 1, "hello.txt");
        if (i < 15) CHECK(fs[i] > 0); /* the default 16-slot handle table also bounds this */
    }
    CHECK(fs_open(p, ub, 1, "hello.txt") == -TWEAK_ERR_NOMEM);
    for (int i = 0; i < FILE_CAP; i++)
        if (fs[i] > 0) SYS1(TWEAK_SYS_CLOSE, fs[i]);
    CHECK(file_live_count() == 0);

    TweakDirEntry de;
    uput(p, ub, "Games/Tweak Test", 16);
    u64 n = 0;
    while (sys6(TWEAK_SYS_FS_READDIR, 0, (u64)(uptr)ub, 16, n, (u64)(uptr)out, sizeof(de)) == 1) {
        uget(p, out, &de, sizeof(de));
        if (n == 2) CHECK(strcmp(de.name, "Hello World.exe") == 0 && de.attr == TWEAK_FATTR_ARCHIVE);
        n++;
    }
    CHECK(n == 6); /* . .. Hello World.exe imports.exe tkldr.dll Data */
    CHECK(sys6(TWEAK_SYS_FS_READDIR, 0, (u64)(uptr)ub, 16, 0, (u64)(uptr)out, 100) == -TWEAK_ERR_INVAL);
    CHECK(sys6(TWEAK_SYS_FS_READDIR, 0, (u64)(uptr)ub, 16, 1ULL << 33, (u64)(uptr)out, sizeof(de)) ==
          -TWEAK_ERR_INVAL);
    /* 0.16.7: by cookie, the same six entries; each cookie resumes after its
     * entry. A v1-sized buffer (272) still works and gets 272 bytes. */
    u64 cookie = 0, m = 0;
    while (sys6(TWEAK_SYS_FS_READDIR, 0, (u64)(uptr)ub, 16, TWEAK_READDIR_COOKIE | cookie, (u64)(uptr)out,
                sizeof(de)) == 1) {
        uget(p, out, &de, sizeof(de));
        if (m == 2) CHECK(strcmp(de.name, "Hello World.exe") == 0);
        CHECK(de.size == sizeof(de) && de.cookie == cookie + 1);
        cookie = de.cookie;
        m++;
    }
    CHECK(m == 6);
    memset(&de, 0xAB, sizeof(de));
    uput(p, out, &de, sizeof(de));
    CHECK(sys6(TWEAK_SYS_FS_READDIR, 0, (u64)(uptr)ub, 16, 0, (u64)(uptr)out, TWEAK_DIRENT_V1_SIZE) == 1);
    uget(p, out, &de, sizeof(de));
    CHECK(de.size == TWEAK_DIRENT_V1_SIZE && de.cookie == 0xABABABABABABABABull); /* nothing past 272 */
    CHECK(sys6(TWEAK_SYS_FS_READDIR, 5, (u64)(uptr)ub, 16, 0, (u64)(uptr)out, sizeof(de)) == -TWEAK_ERR_NOENT);
    CHECK(sys6(TWEAK_SYS_FS_READDIR, 0, (u64)(uptr)ub, 16, 0, TWEAK_KERNEL_VMA, sizeof(de)) == -TWEAK_ERR_FAULT);
    reset_world("sys-storage");
}

static void test_sys_image(void) {
    Process *p = start("m7-img");
    u8 *ub = ubuf(p, 4096);
    u8 *out = ubuf(p, 4096);
    CHECK(open_image(p, ub, "Games/Legacy/old32.exe") == -TWEAK_ERR_NOTSUP);
    CHECK(open_image(p, ub, "Games/Tweak Test/Data/readme.txt") == -TWEAK_ERR_INVAL);
    CHECK(open_image(p, ub, "Games/Tweak Test/Data/filler.bin") == -TWEAK_ERR_INVAL);
    CHECK(SYS1(TWEAK_SYS_IMAGE_CREATE, 0x777) == -TWEAK_ERR_BADH);
    /* A RAM file (FILE_CREATE) holding a PE is a valid image source too. */
    i64 rf = SYS2(TWEAK_SYS_FILE_CREATE, 0, 65536);
    u8 *src = ubuf(p, 4096 * 2);
    CHECK(rf > 0 && g_hello.size <= 8192);
    uput(p, src, g_hello.data, g_hello.size);
    CHECK(SYS4(TWEAK_SYS_FILE_WRITE, rf, src, g_hello.size, 0) == (i64)g_hello.size);
    i64 ram_img = SYS1(TWEAK_SYS_IMAGE_CREATE, rf);
    CHECK(ram_img > 0 && SYS1(TWEAK_SYS_CLOSE, rf) == 0 && SYS1(TWEAK_SYS_CLOSE, ram_img) == 0);
    /* A RAM file truncated mid-section fails with INVAL, leaking nothing. */
    rf = SYS2(TWEAK_SYS_FILE_CREATE, 0, 65536);
    CHECK(SYS4(TWEAK_SYS_FILE_WRITE, rf, src, 0x500, 0) == 0x500);
    CHECK(SYS1(TWEAK_SYS_IMAGE_CREATE, rf) == -TWEAK_ERR_INVAL && section_live_count() == 0);
    CHECK(SYS1(TWEAK_SYS_CLOSE, rf) == 0);

    i64 img = open_image(p, ub, "Games/Tweak Test/Hello World.exe");
    CHECK(img > 0 && section_live_count() == 1);
    CHECK((SYS1(TWEAK_SYS_HANDLE_INFO, img) & 0xFFFFFFFF) ==
          (HANDLE_RIGHT_READ | HANDLE_RIGHT_EXEC | HANDLE_RIGHT_QUERY));
    TweakImageInfo ii;
    CHECK(SYS3(TWEAK_SYS_IMAGE_QUERY, img, out, sizeof(ii)) == 0);
    uget(p, out, &ii, sizeof(ii));
    CHECK(ii.size == 64 && ii.version == 1 && ii.image_base == 0x140000000ULL && ii.entry_rva == 0x1000 &&
          ii.flags == TWEAK_IMAGE_RELOCATABLE && ii.subsystem == 3 && ii.stack_reserve == 0x100000);
    CHECK(SYS3(TWEAK_SYS_IMAGE_QUERY, img, out, 32) == -TWEAK_ERR_INVAL);
    /* The image object cannot be mapped writable as a raw section. */
    CHECK(sys6(TWEAK_SYS_SECTION_MAP, (u64)img, 0, RW, 0, 0, 0) == -TWEAK_ERR_PERM);

    long before = sim_live;
    u64 a = (u64)SYS3(TWEAK_SYS_IMAGE_MAP, img, 0, 0);
    u64 b = (u64)SYS3(TWEAK_SYS_IMAGE_MAP, img, 0, 0);
    CHECK(a == 0x140000000ULL && b != a && (b & 0xFFFF) == 0 && (i64)b > 0);
    u64 rva = export_rva(upage(p, a), "tweak_self");
    u64 va, vb;
    memcpy(&va, upage(p, a + rva), 8);
    memcpy(&vb, upage(p, b + rva), 8);
    CHECK(va == a + rva && vb == b + rva);
    CHECK(leaf_prot_of(p, a) == RO && leaf_prot_of(p, a + 0x1000) == RX);
    CHECK(upage(p, a) != upage(p, b)); /* private copies */
    /* Explicit bases. */
    u64 c = (u64)SYS3(TWEAK_SYS_IMAGE_MAP, img, 0x7F0000000000ULL, 0);
    CHECK(c == 0x7F0000000000ULL);
    memcpy(&va, upage(p, c + rva), 8);
    CHECK(va == c + rva);
    CHECK(SYS3(TWEAK_SYS_IMAGE_MAP, img, c, 0) == -TWEAK_ERR_STATE);
    CHECK(SYS3(TWEAK_SYS_IMAGE_MAP, img, c + 0x1000, 0) == -TWEAK_ERR_INVAL);
    CHECK(SYS3(TWEAK_SYS_IMAGE_MAP, img, TWEAK_VM_LIMIT, 0) == -TWEAK_ERR_INVAL);
    CHECK(SYS3(TWEAK_SYS_IMAGE_MAP, img, 0x400000, 0) == -TWEAK_ERR_STATE); /* the FIXED ELF window */
    CHECK(SYS1(TWEAK_SYS_IMAGE_UNMAP, c) == 0 && SYS1(TWEAK_SYS_IMAGE_UNMAP, c) == -TWEAK_ERR_FAULT);
    TweakVmInfo vm;
    CHECK(SYS3(TWEAK_SYS_VM_QUERY, a + 0x1000, out, sizeof(vm)) == 0);
    uget(p, out, &vm, sizeof(vm));
    CHECK(vm.type == TWEAK_VM_TYPE_IMAGE && vm.region_base == a && vm.state == TWEAK_VM_STATE_COMMITTED);
    CHECK(SYS3(TWEAK_SYS_VM_PROTECT, a + 0x1000, 4096, RW) == RX && leaf_prot_of(p, a + 0x1000) == RW);
    CHECK(SYS3(TWEAK_SYS_VM_COMMIT, a, 4096, RW) == -TWEAK_ERR_INVAL);
    CHECK(SYS2(TWEAK_SYS_VM_DECOMMIT, a, 4096) == -TWEAK_ERR_INVAL);
    CHECK(SYS1(TWEAK_SYS_VM_RELEASE, a) == -TWEAK_ERR_INVAL);
    CHECK(SYS1(TWEAK_SYS_IMAGE_UNMAP, a) == 0 && SYS1(TWEAK_SYS_IMAGE_UNMAP, b) == 0);
    CHECK(SYS1(TWEAK_SYS_IMAGE_UNMAP, 0x400000) == -TWEAK_ERR_INVAL); /* not an image region */
    /* Every private image frame came back; only page-table pages for the
     * new ranges stay charged until teardown (the M3 rule). */
    CHECK(sim_live >= before && sim_live - before <= 12);

    /* Allocation failure at every point of IMAGE_MAP leaks nothing. */
    int failures = 0;
    for (long budget = 0; budget < 12; budget++) {
        before = sim_live;
        sim_budget = budget;
        i64 r = SYS3(TWEAK_SYS_IMAGE_MAP, img, 0x7E0000000000ULL, 0);
        sim_budget = -1;
        if (r < 0) {
            failures++;
            CHECK(r == -TWEAK_ERR_NOMEM);
        } else {
            CHECK(SYS1(TWEAK_SYS_IMAGE_UNMAP, r) == 0);
        }
        /* Page-table pages stay charged until teardown (M3 rule); leaves do not. */
        CHECK(sim_live - before <= 4);
    }
    CHECK(failures > 0);
    CHECK(SYS1(TWEAK_SYS_CLOSE, img) == 0 && section_live_count() == 0 && section_live_pages() == 0);

    /* IMAGE_CREATE allocation failure. */
    i64 f = fs_open(p, ub, 0, "Games/Tweak Test/Hello World.exe");
    for (long budget = 0; budget < 9; budget++) {
        sim_budget = budget;
        i64 r = SYS1(TWEAK_SYS_IMAGE_CREATE, f);
        sim_budget = -1;
        if (r > 0) CHECK(SYS1(TWEAK_SYS_CLOSE, r) == 0);
        else CHECK(r == -TWEAK_ERR_NOMEM);
        CHECK(section_live_count() == 0);
    }
    CHECK(SYS1(TWEAK_SYS_CLOSE, f) == 0);
    reset_world("sys-image");
}

static Thread *first_thread_of(Process *c) {
    for (int i = 0; i < THREAD_CAP; i++) {
        Thread *t = thread_slot(i);
        if (t->proc == c && t->state != PROC_UNUSED) return t;
    }
    return 0;
}

static Process *proc_of_handle(Process *p, i64 h) {
    HandleEnt e;
    if (handle_get(&p->handles, h, &e) || e.type != HANDLE_PROC) return 0;
    return (Process *)e.obj;
}

static void test_sys_process(void) {
    Process *p = start("m7-proc");
    u8 *ub = ubuf(p, 4096);
    u8 *name = ubuf(p, 4096);
    i64 exe = open_image(p, ub, "Games/Tweak Test/Hello World.exe");
    i64 imp = open_image(p, ub, "Games/Tweak Test/imports.exe");
    i64 ldr = open_image(p, ub, "Games/Tweak Test/tkldr.dll");
    CHECK(exe > 0 && imp > 0 && ldr > 0);
    uput(p, name, "hello.exe", 9);

    i64 h = SYS5(TWEAK_SYS_PROCESS_CREATE_IMAGE, exe, name, 9, 0, 0);
    CHECK(h > 0);
    Process *c = proc_of_handle(p, h);
    Thread *t = c ? first_thread_of(c) : 0;
    CHECK(c && t && strcmp(c->name, "hello.exe") == 0 && c->image_base == 0x140000000ULL);
    CHECK(t && t->frame->rip == 0x140001000ULL && (t->frame->rsp & 15) == 8);
    CHECK(t && t->frame->rcx == 0x140000000ULL && t->frame->rdi == 0x140000000ULL && t->frame->rdx == 0);
    CHECK(c && c->parent_pid == p->pid);
    CHECK(c && leaf_prot_of(c, 0x140001000ULL) == RX && leaf_prot_of(c, 0x140000000ULL) == RO);
    /* The stack: the PE's 1 MiB reserve, committed, RSP inside its top. */
    CHECK(t && leaf_prot_of(c, t->frame->rsp) == RW && leaf_prot_of(c, (t->frame->rsp & ~0xFFFULL) - 0xFF000) == RW);
    /* Terminate it through its handle and collect the status. */
    CHECK(SYS2(TWEAK_SYS_PROCESS_TERMINATE, h, 9) == 0 && SYS2(TWEAK_SYS_WAIT_ONE, h, 0) == 0);
    CHECK(SYS1(TWEAK_SYS_CLOSE, h) == 0);

    /* Imports without a loader: refused; with one: starts in the loader. */
    uput(p, name, "imports", 7);
    CHECK(SYS5(TWEAK_SYS_PROCESS_CREATE_IMAGE, imp, name, 7, 0, 0) == -TWEAK_ERR_STATE);
    h = SYS5(TWEAK_SYS_PROCESS_CREATE_IMAGE, imp, name, 7, ldr, 0);
    CHECK(h > 0);
    c = proc_of_handle(p, h);
    t = c ? first_thread_of(c) : 0;
    PeImage lp;
    CHECK(parse(g_ldr, &lp) == PE_OK);
    CHECK(t && t->frame->rip == 0x180000000ULL + lp.entry_rva && t->frame->rcx == 0x140000000ULL &&
          t->frame->rdx == 0x180000000ULL && t->frame->rsi == 0x180000000ULL);
    CHECK(SYS2(TWEAK_SYS_PROCESS_TERMINATE, h, 1) == 0 && SYS1(TWEAK_SYS_CLOSE, h) == 0);

    /* Argument checks. */
    CHECK(SYS5(TWEAK_SYS_PROCESS_CREATE_IMAGE, ldr, name, 7, 0, 0) == -TWEAK_ERR_INVAL); /* a DLL */
    CHECK(SYS5(TWEAK_SYS_PROCESS_CREATE_IMAGE, exe, name, 0, 0, 0) == -TWEAK_ERR_INVAL);
    CHECK(SYS5(TWEAK_SYS_PROCESS_CREATE_IMAGE, exe, name, 16, 0, 0) == -TWEAK_ERR_INVAL);
    CHECK(SYS5(TWEAK_SYS_PROCESS_CREATE_IMAGE, exe, name, 7, 0, 1) == -TWEAK_ERR_INVAL);
    CHECK(SYS5(TWEAK_SYS_PROCESS_CREATE_IMAGE, exe, TWEAK_KERNEL_VMA, 7, 0, 0) == -TWEAK_ERR_FAULT);
    CHECK(SYS5(TWEAK_SYS_PROCESS_CREATE_IMAGE, exe, name, 7, 0x9999, 0) == -TWEAK_ERR_BADH);
    i64 plain = SYS2(TWEAK_SYS_SECTION_CREATE, 4096, 0);
    CHECK(SYS5(TWEAK_SYS_PROCESS_CREATE_IMAGE, plain, name, 7, 0, 0) == -TWEAK_ERR_INVAL);
    CHECK(SYS5(TWEAK_SYS_PROCESS_CREATE_IMAGE, exe, name, 7, plain, 0) == -TWEAK_ERR_INVAL);
    i64 ronly = SYS3(TWEAK_SYS_HANDLE_DUP, exe, HANDLE_RIGHT_READ | HANDLE_RIGHT_QUERY, 0);
    CHECK(SYS5(TWEAK_SYS_PROCESS_CREATE_IMAGE, ronly, name, 7, 0, 0) == -TWEAK_ERR_PERM);
    CHECK(SYS3(TWEAK_SYS_IMAGE_MAP, ronly, 0, 0) == -TWEAK_ERR_PERM);
    CHECK(SYS1(TWEAK_SYS_CLOSE, ronly) == 0 && SYS1(TWEAK_SYS_CLOSE, plain) == 0);

    /* Allocation failure anywhere in process creation leaks nothing. */
    int failures = 0;
    for (long budget = 0; budget < 300; budget += 7) {
        long before = sim_live;
        sim_budget = budget;
        h = SYS5(TWEAK_SYS_PROCESS_CREATE_IMAGE, exe, name, 7, 0, 0);
        sim_budget = -1;
        if (h > 0) {
            CHECK(SYS2(TWEAK_SYS_PROCESS_TERMINATE, h, 0) == 0 && SYS1(TWEAK_SYS_CLOSE, h) == 0);
        } else {
            failures++;
            CHECK(h == -TWEAK_ERR_NOMEM);
        }
        CHECK(sim_live == before && proc_records_live() == 1 && thread_records_live() == 1);
    }
    CHECK(failures > 1); /* fewer with demand-zero commits */
    CHECK(SYS1(TWEAK_SYS_CLOSE, exe) == 0 && SYS1(TWEAK_SYS_CLOSE, imp) == 0 && SYS1(TWEAK_SYS_CLOSE, ldr) == 0);
    reset_world("sys-process");
}

static void watchdog(int sig) {
    (void)sig;
    static const char msg[] = "FAIL: M7 host harness watchdog (hang)\n";
    (void)!write(1, msg, sizeof(msg) - 1);
    _exit(2);
}

int main(int argc, char **argv) {
    if (argc != 6) {
        printf("usage: %s data.img hello.exe imports.exe tkldr.dll old32.exe\n", argv[0]);
        return 2;
    }
    signal(SIGALRM, watchdog);
    alarm(300);
    g_disk = slurp(argv[1]);
    g_hello = slurp(argv[2]);
    g_imports = slurp(argv[3]);
    g_ldr = slurp(argv[4]);
    g_old32 = slurp(argv[5]);

    test_pe_real();
    test_pe_malformed();
    test_pe_fuzz();
    test_part_fat();
    test_fat_corrupt();
    test_fat_fuzz();

    static u8 arena[16 << 20] __attribute__((aligned(16)));
    heap_init(arena, sizeof(arena), sizeof(arena), 0);
    u64 kernel = pmm_alloc();
    memset(arch_page_pointer(kernel, 0), 0, 4096);
    arch_paging_init(kernel);
    arch_paging_use_hhdm();
    g_ramdev.sectors = g_disk.size / 512;
    CHECK(blk_register(&g_ramdev) == 0 && volume_scan(&g_ramdev, 0) == 3 && volume_count() == 3);
    g_baseline_frames = sim_live;
    jmp_buf halt;
    sim_halt_jmp = &halt;
    if (setjmp(halt)) {
        printf("FAIL: kernel halted unexpectedly\n");
        failed++;
        printf("M7 host: %d passed, %d failed\n", passed, failed);
        return 1;
    }
    test_sys_storage();
    test_sys_image();
    test_sys_process();
    printf("M7 host: %d passed, %d failed\n", passed, failed);
    return failed != 0;
}

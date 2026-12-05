/* M8 host harness: native ELF executables, PROCESS_SPAWN and the startup
 * block, pipes, keyboard input and display ownership.
 *
 * Part 1 runs the pure ELF loader (kernel/core/elfexe.c) on the real native
 * binaries built from native/ (rustc static PIE) and on corrupted copies,
 * plus a mutation fuzzer, and the pure PS/2 decoder. Part 2 links the
 * production syscall/process/VM code unchanged, with build/data.img as a
 * RAM block device, and drives the M8 calls through syscall_dispatch()
 * with allocation-failure injection and exact frame accounting.
 *
 * M12 adds the USB HID layer (kernel/core/hid.c): configuration descriptor
 * parsing on real-device layouts, malformed and fuzzed descriptors, the
 * xHCI interval conversion, and keyboard/mouse boot reports turned into
 * input events read back through INPUT_READ. M13 adds hubs: hub interfaces
 * and descriptors, port speeds, route strings, and releasing a vanished
 * keyboard's keys. */
#include "kstubs.h"

#include "kernel/platform/pc/ps2.h"
#include "tweak/accept.h"
#include "tweak/arch.h"
#include "tweak/display.h"
#include "tweak/elfexe.h"
#include "tweak/heap.h"
#include "tweak/hid.h"
#include "tweak/usbstor.h"
#include "tweak/ventoy.h"
#include "tweak/input.h"
#include "tweak/io.h"
#include "tweak/kproc.h"
#include "tweak/layout.h"
#include "tweak/pcidev.h"
#include "tweak/pipe.h"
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

static Blob g_disk, g_hello, g_init, g_tsh, g_m4child;

static u16 rd16(const u8 *p) { return (u16)(p[0] | (p[1] << 8)); }
static u32 rd32(const u8 *p) { return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24); }
static u64 rd64(const u8 *p) { return (u64)rd32(p) | ((u64)rd32(p + 4) << 32); }
static void wr32(u8 *p, u32 v) { p[0] = (u8)v; p[1] = (u8)(v >> 8); p[2] = (u8)(v >> 16); p[3] = (u8)(v >> 24); }
static void wr64(u8 *p, u64 v) { wr32(p, (u32)v); wr32(p + 4, (u32)(v >> 32)); }

/* ------------------------------------------------------------- ELF */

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

static int parse(Blob b, ElfExe *e) {
    return elfexe_parse(b.data, b.size < 65536 ? b.size : 65536, b.size, e);
}

static u8 *ph_of(Blob b, int i) { return b.data + rd64(b.data + 32) + (u64)i * 56; }
static int phnum(Blob b) { return rd16(b.data + 56); }
static int find_ph(Blob b, u32 type) {
    for (int i = 0; i < phnum(b); i++)
        if (rd32(ph_of(b, i)) == type) return i;
    return -1;
}

static void test_elf_real(void) {
    Blob bins[3] = {g_hello, g_init, g_tsh};
    for (int k = 0; k < 3; k++) {
        ElfExe e;
        CHECK(parse(bins[k], &e) == ELFEXE_OK && e.pie && e.lo == 0 && e.nseg >= 3 && e.dyn_vaddr != 0);
        int rx = 0, rw = 0;
        for (u32 i = 0; i < e.nseg; i++) {
            rx += e.seg[i].prot == RX;
            rw += e.seg[i].prot == RW;
        }
        CHECK(rx == 1 && rw >= 1);
        /* Load at two bases: every 8-byte word that differs differs by
         * exactly the base delta (only RELATIVE relocations), and some do. */
        u64 n = (e.hi - e.lo) / 4096;
        Pages a = {calloc(n, 4096), n}, b = {calloc(n, 4096), n};
        CHECK(elfexe_load(&e, blob_read, &bins[k], page_fn, &a) == ELFEXE_OK);
        CHECK(elfexe_load(&e, blob_read, &bins[k], page_fn, &b) == ELFEXE_OK);
        CHECK(elfexe_relocate(&e, 0x10000000ULL, page_fn, &a) == ELFEXE_OK);
        CHECK(elfexe_relocate(&e, 0x7F0000000000ULL, page_fn, &b) == ELFEXE_OK);
        u64 diffs = 0, bad = 0;
        for (u64 off = 0; off + 8 <= n * 4096; off += 8) {
            u64 x = rd64(a.pages + off), y = rd64(b.pages + off);
            if (x != y) {
                diffs++;
                bad += y - x != 0x7F0000000000ULL - 0x10000000ULL;
            }
        }
        CHECK(diffs > 0 && bad == 0);
        CHECK(elfexe_page_prot(&e, 0) == RO && elfexe_page_prot(&e, n) == 0);
        free(a.pages);
        free(b.pages);
    }
    /* The embedded M1-M5 programs are ET_EXEC and load too. */
    ElfExe e;
    CHECK(parse(g_m4child, &e) == ELFEXE_OK && !e.pie && e.lo == 0x400000);
    CHECK(elfexe_relocate(&e, 0x400000, page_fn, 0) == ELFEXE_OK); /* nothing to do */
    CHECK(strcmp(elfexe_strerror(ELFEXE_E_DYNAMIC), "dynamic linking") == 0);
}

typedef void (*Mut)(Blob b);
static void x_magic(Blob b) { b.data[1] = 'X'; }
static void x_class32(Blob b) { b.data[4] = 1; }
static void x_bigendian(Blob b) { b.data[5] = 2; }
static void x_machine(Blob b) { b.data[18] = 0xB7; } /* AArch64 */
static void x_rel(Blob b) { b.data[16] = 1; }
static void x_phentsize(Blob b) { b.data[54] = 32; }
static void x_phoff(Blob b) { wr64(b.data + 32, 0x7FFFFFFF); }
static void x_interp(Blob b) { wr32(ph_of(b, find_ph(b, 1)), 3); }
/* A TLS segment whose image lies outside every PT_LOAD (0.16.6 accepts
 * TLS only inside the loaded image). */
static void x_tls(Blob b) {
    u8 *p = ph_of(b, find_ph(b, 2));
    wr32(p, 7);
    wr64(p + 16, 0x7FFF00000000ULL);
}
static void x_wx(Blob b) { wr32(ph_of(b, find_ph(b, 1)) + 4, 7); }
static void x_filesz(Blob b) { wr64(ph_of(b, find_ph(b, 1)) + 32, 0x7FFFFFFFFFULL); }
static void x_congruent(Blob b) { u8 *p = ph_of(b, find_ph(b, 1)); wr64(p + 16, rd64(p + 16) + 4); }
static void x_entry(Blob b) { wr64(b.data + 24, 0x10); }
static void x_overlap(Blob b) {
    /* Move the second PT_LOAD onto the first one's page. */
    int first = find_ph(b, 1);
    for (int i = first + 1; i < phnum(b); i++) {
        u8 *p = ph_of(b, i);
        if (rd32(p) == 1) {
            wr64(p + 16, rd64(ph_of(b, first) + 16) + (rd64(p + 8) & 0xFFF));
            return;
        }
    }
}
static void x_huge(Blob b) {
    u8 *p = ph_of(b, find_ph(b, 1));
    wr64(p + 40, 300ULL << 20);
}

static void test_elf_malformed(void) {
    static const struct {
        Mut fn;
        int want;
    } cases[] = {
        {x_magic, ELFEXE_E_FORMAT},    {x_class32, ELFEXE_E_MACHINE},  {x_bigendian, ELFEXE_E_MACHINE},
        {x_machine, ELFEXE_E_MACHINE}, {x_rel, ELFEXE_E_FORMAT},       {x_phentsize, ELFEXE_E_FORMAT},
        {x_phoff, ELFEXE_E_FORMAT},    {x_interp, ELFEXE_E_DYNAMIC},   {x_tls, ELFEXE_E_FORMAT},
        {x_wx, ELFEXE_E_POLICY},       {x_filesz, ELFEXE_E_FORMAT},    {x_congruent, ELFEXE_E_POLICY},
        {x_entry, ELFEXE_E_FORMAT},    {x_overlap, ELFEXE_E_POLICY},   {x_huge, ELFEXE_E_POLICY},
    };
    for (u32 i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        Blob b = dup_blob(g_hello);
        cases[i].fn(b);
        ElfExe e;
        int rc = parse(b, &e);
        if (rc != cases[i].want) printf("  case %u: got %d (%s) want %d\n", i, rc, e.error, cases[i].want);
        CHECK(rc == cases[i].want);
        free(b.data);
    }
    ElfExe e;
    CHECK(elfexe_parse(g_hello.data, 40, g_hello.size, &e) == ELFEXE_E_FORMAT);
    CHECK(elfexe_parse(g_hello.data, g_hello.size, g_hello.size - 1, &e) == ELFEXE_E_FORMAT);

    /* Dynamic-section damage fails relocation, never writes outside. */
    CHECK(parse(g_hello, &e) == ELFEXE_OK);
    u64 n = (e.hi - e.lo) / 4096;
    Pages pg = {calloc(n, 4096), n};
    CHECK(elfexe_load(&e, blob_read, &g_hello, page_fn, &pg) == ELFEXE_OK);
    u8 *dyn = pg.pages + (e.dyn_vaddr - e.lo);
    u8 save[256];
    memcpy(save, dyn, sizeof(save));
    wr64(dyn, 1); /* DT_NEEDED as the first tag */
    CHECK(elfexe_relocate(&e, 0x10000000, page_fn, &pg) == ELFEXE_E_DYNAMIC);
    memcpy(dyn, save, sizeof(save));
    for (int i = 0; i < 16; i++) {
        if (rd64(dyn + i * 16) == 9) wr64(dyn + i * 16 + 8, 16); /* RELAENT */
    }
    CHECK(elfexe_relocate(&e, 0x10000000, page_fn, &pg) == ELFEXE_E_RELOC);
    memcpy(dyn, save, sizeof(save));
    for (int i = 0; i < 16; i++) {
        if (rd64(dyn + i * 16) == 7) wr64(dyn + i * 16 + 8, 0x7FFFFFFF); /* RELA outside */
    }
    CHECK(elfexe_relocate(&e, 0x10000000, page_fn, &pg) == ELFEXE_E_RELOC);
    memcpy(dyn, save, sizeof(save));
    /* A relocation type other than RELATIVE. */
    u64 rela = 0;
    for (int i = 0; i < 16; i++)
        if (rd64(dyn + i * 16) == 7) rela = rd64(dyn + i * 16 + 8);
    CHECK(rela != 0);
    u8 *r = pg.pages + rela - e.lo;
    u64 info = rd64(r + 8);
    wr64(r + 8, 1); /* R_X86_64_64 */
    CHECK(elfexe_relocate(&e, 0x10000000, page_fn, &pg) == ELFEXE_E_RELOC);
    wr64(r + 8, info);
    CHECK(elfexe_relocate(&e, 0x10000000, page_fn, &pg) == ELFEXE_OK);

    /*
     * A PLT table: accepted when every entry is R_X86_64_NONE (what the
     * linker leaves after relaxing __tls_get_addr), refused when an entry
     * needs a dynamic linker, and bounds-checked like RELA.
     */
    int spare[2], ns = 0;
    for (int i = 0; i < 16 && ns < 2; i++) {
        u64 t = rd64(dyn + i * 16);
        if (t == 0) break;
        if (t != 7 && t != 8 && t != 9) spare[ns++] = i;
    }
    CHECK(ns == 2);
    if (ns == 2) {
        u64 zero_at = e.hi - 24; /* the image's zero-filled tail */
        CHECK(memcmp(pg.pages + (zero_at - e.lo), (u8[24]){0}, 24) == 0);
        struct { u64 jmprel, pltrel; int want; } cases[] = {
            {zero_at, 7, ELFEXE_OK},             /* one NONE entry */
            {rela, 7, ELFEXE_E_DYNAMIC},         /* a RELATIVE entry in the PLT */
            {zero_at, 17, ELFEXE_E_RELOC},       /* DT_PLTREL = DT_REL */
            {e.hi + 4096, 7, ELFEXE_E_RELOC},    /* outside the image */
        };
        for (unsigned c = 0; c < sizeof(cases) / sizeof(cases[0]); c++) {
            memcpy(dyn, save, sizeof(save));
            wr64(dyn + spare[0] * 16, 23); /* DT_JMPREL */
            wr64(dyn + spare[0] * 16 + 8, cases[c].jmprel);
            wr64(dyn + spare[1] * 16, cases[c].pltrel == 7 ? 2 : 20);
            wr64(dyn + spare[1] * 16 + 8, cases[c].pltrel == 7 ? 24 : cases[c].pltrel);
            CHECK(elfexe_relocate(&e, 0x10000000, page_fn, &pg) == cases[c].want);
        }
        memcpy(dyn, save, sizeof(save));
    }
    free(pg.pages);
}

static void test_elf_fuzz(void) {
    Blob srcs[3] = {g_hello, g_init, g_m4child};
    u64 seed = 0xE1F;
    int accepted = 0;
    for (int iter = 0; iter < 20000; iter++) {
        Blob b = dup_blob(srcs[iter % 3]);
        int flips = 1 + (int)(seed % 5);
        for (int k = 0; k < flips; k++) {
            seed = seed * 6364136223846793005ULL + 1442695040888963407ULL;
            u64 limit = rd64(b.data + 32) + (u64)phnum(b) * 56;
            if (limit > b.size || limit < 64) limit = 512;
            u64 at = (seed >> 33) % limit;
            b.data[at] ^= (u8)(1u << ((seed >> 20) & 7));
        }
        ElfExe e;
        if (parse(b, &e) == ELFEXE_OK) {
            accepted++;
            u64 n = (e.hi - e.lo) / 4096;
            Pages pg = {calloc(n ? n : 1, 4096), n};
            if (elfexe_load(&e, blob_read, &b, page_fn, &pg) == ELFEXE_OK) {
                (void)elfexe_relocate(&e, 0x10000000, page_fn, &pg);
            }
            free(pg.pages);
        }
        free(b.data);
    }
    printf("  elf fuzz: 20000 mutants, %d accepted\n", accepted);
    CHECK(accepted > 0);
}

static void test_ps2(void) {
    int pr = 0;
    CHECK(ps2_decode(0x1E, &pr) == 0x04 && pr == 1);  /* A down */
    CHECK(ps2_decode(0x9E, &pr) == 0x04 && pr == 0);  /* A up */
    CHECK(ps2_decode(0x1C, &pr) == 0x28 && pr == 1);  /* Enter */
    CHECK(ps2_decode(0xE0, &pr) == 0);                /* prefix */
    CHECK(ps2_decode(0x48, &pr) == 0x52 && pr == 1);  /* Up */
    CHECK(ps2_decode(0xE0, &pr) == 0 && ps2_decode(0xC8, &pr) == 0x52 && pr == 0);
    CHECK(ps2_decode(0xE0, &pr) == 0 && ps2_decode(0x1D, &pr) == 0xE4); /* right ctrl */
    CHECK(ps2_decode(0x1D, &pr) == 0xE0);             /* left ctrl (prefix consumed) */
    CHECK(ps2_decode(0xE0, &pr) == 0 && ps2_decode(0x2A, &pr) == 0); /* print-screen shim ignored */
    CHECK(ps2_decode(0xFA, &pr) == 0 && ps2_decode(0x7F, &pr) == 0); /* ACK, unmapped */
    CHECK(ps2_decode(0x39, &pr) == 0x2C && ps2_decode(0x58, &pr) == 0x45); /* space, F12 */
}

/* ------------------------------------------------- syscall harness */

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

/* Memory the kernel mapped itself (images, stacks, startup blocks). */
static u8 *upage(Process *p, u64 va) {
    u64 leaf = 0;
    if (arch_user_probe(p->cr3, va & ~0xFFFULL, &leaf, 0) != 0) return 0;
    return (u8 *)arch_page_pointer(leaf & 0x000FFFFFFFFFF000ULL, 1) + (va & 0xFFF);
}
static void cget(Process *p, u64 va, void *dst, u64 len) {
    for (u64 i = 0; i < len; i++) ((u8 *)dst)[i] = *upage(p, va + i);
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
                file_live_count() == 0 && pipe_live_count() == 0 && sim_live == g_baseline_frames &&
                !accept_page_leak();
    if (!clean) {
        printf("reset %s: procs=%u threads=%u sec=%u files=%u pipes=%u frames=%ld/%ld\n", label, proc_records_live(),
               thread_records_live(), section_live_count(), file_live_count(), pipe_live_count(), sim_live,
               g_baseline_frames);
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

typedef struct {
    Blob *disk;
} Ram;
static int ram_read(BlockDev *dev, u64 lba, u32 count, void *buf) {
    Ram *r = dev->priv;
    if (lba * 512 > r->disk->size || (u64)count * 512 > r->disk->size - lba * 512) return -1;
    memcpy(buf, r->disk->data + lba * 512, (u64)count * 512);
    return 0;
}
static Ram g_ram = {&g_disk};
static BlockDev g_ramdev = {"ram0", 0, ram_read, 0, 0, &g_ram};

/* Native system files live on the TweakFS root (volume 2) since M9; the
 * Windows fixtures stay on the FAT32 volume 0. */
static i64 fs_open(Process *p, u8 *ub, const char *path) {
    (void)p;
    memcpy(ub, path, strlen(path));
    u64 vol = strncmp(path, "TweakOS/", 8) == 0 ? 2 : 0;
    return SYS4(TWEAK_SYS_FS_OPEN, vol, ub, strlen(path), 0);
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

static void fill_spawn(TweakSpawn *s, u8 *strs, u64 alen, u64 elen, const char *name) {
    memset(s, 0, sizeof(*s));
    s->size = sizeof(*s);
    s->version = TWEAK_SPAWN_VERSION;
    s->args = (u64)(uptr)strs;
    s->args_len = alen;
    s->env = (u64)(uptr)(strs + alen);
    s->env_len = elen;
    strncpy(s->name, name, 15);
}

static void test_sys_spawn(void) {
    Process *p = start("m8-spawn");
    u8 *ub = ubuf(p, 4096);
    u8 *req_page = ubuf(p, 4096);
    u8 *strs = ubuf(p, 65536);
    i64 f = fs_open(p, ub, "TweakOS/System/hello");
    CHECK(f > 0);
    i64 ids[2] = {0, 0};
    i64 *idp = (i64 *)ubuf(p, 4096);
    CHECK(SYS1(TWEAK_SYS_PIPE_CREATE, idp) == 0);
    ids[0] = idp[0];
    ids[1] = idp[1];
    CHECK(ids[0] > 0 && ids[1] > 0 && pipe_live_count() == 1);

    static const char args[] = "hello\0one\0two\0";
    static const char env[] = "TWEAKOS=native\0HOME=0:/\0";
    memcpy(strs, args, sizeof(args) - 1);
    memcpy(strs + sizeof(args) - 1, env, sizeof(env) - 1);
    TweakSpawn *req = (TweakSpawn *)req_page;
    fill_spawn(req, strs, sizeof(args) - 1, sizeof(env) - 1, "hello");
    req->nhandles = 3;
    req->handles[0] = 0;      /* no stdin */
    req->handles[1] = ids[1]; /* stdout: the write end */
    req->handles[2] = ids[1];
    req->rights[2] = HANDLE_RIGHT_WRITE; /* narrowed */
    i64 h = SYS3(TWEAK_SYS_PROCESS_SPAWN, f, req, sizeof(*req));
    CHECK(h > 0);
    Process *c = proc_of_handle(p, h);
    Thread *t = c ? first_thread_of(c) : 0;
    CHECK(c && t && strcmp(c->name, "hello") == 0 && c->parent_pid == p->pid);
    ElfExe e;
    CHECK(parse(g_hello, &e) == ELFEXE_OK);
    CHECK(t && c->image_base == 0x10000000ULL && t->frame->rip == c->image_base + e.entry);
    CHECK(t && (t->frame->rsp & 15) == 8 && leaf_prot_of(c, t->frame->rsp) == RW);
    CHECK(c && leaf_prot_of(c, c->image_base) == RO);
    /* The startup block: read-only, every field as documented. */
    TweakStartup st;
    u64 sb = t ? t->frame->rdi : 0;
    CHECK(sb && leaf_prot_of(c, sb) == RO);
    if (sb) {
        cget(c, sb, &st, sizeof(st));
        CHECK(st.size == sizeof(st) && st.version == 1 && st.pid == c->pid && st.argc == 3 && st.envc == 2);
        CHECK(st.image_base == c->image_base && st.stack_size == TWEAK_NATIVE_STACK && st.nhandles == 3);
        CHECK(st.handles[0] == 0 && st.handles[1] > 0 && st.handles[2] > 0 && st.handles[1] != st.handles[2]);
        u64 a2 = 0;
        cget(c, st.argv + 16, &a2, 8);
        char s[8] = {0};
        cget(c, a2, s, 4);
        CHECK(strcmp(s, "two") == 0);
        u64 e1 = 0;
        char ev[16] = {0};
        cget(c, st.envp + 8, &e1, 8);
        cget(c, e1, ev, 8);
        CHECK(strcmp(ev, "HOME=0:/") == 0);
        HandleEnt he;
        CHECK(handle_get(&c->handles, st.handles[1], &he) == 0 && he.type == HANDLE_PIPE &&
              he.flags == (HANDLE_RIGHT_WRITE | HANDLE_RIGHT_WAIT | HANDLE_RIGHT_QUERY));
        CHECK(handle_get(&c->handles, st.handles[2], &he) == 0 && he.flags == HANDLE_RIGHT_WRITE);
    }
    /* Closing the parent's write end keeps the pipe open (the child holds
     * two references); killing the child then gives the reader EOF. */
    CHECK(SYS1(TWEAK_SYS_CLOSE, ids[1]) == 0);
    CHECK(SYS3(TWEAK_SYS_PIPE_READ, ids[0], ub, 16) == -TWEAK_ERR_AGAIN);
    CHECK(SYS2(TWEAK_SYS_PROCESS_TERMINATE, h, 4) == 0);
    CHECK(SYS3(TWEAK_SYS_PIPE_READ, ids[0], ub, 16) == 0); /* EOF */
    CHECK(SYS1(TWEAK_SYS_CLOSE, h) == 0 && SYS1(TWEAK_SYS_CLOSE, ids[0]) == 0 && pipe_live_count() == 0);

    /* Validation. */
    fill_spawn(req, strs, sizeof(args) - 1, 0, "x");
    CHECK(SYS3(TWEAK_SYS_PROCESS_SPAWN, f, req, sizeof(*req) - 1) == -TWEAK_ERR_INVAL);
    CHECK(SYS3(TWEAK_SYS_PROCESS_SPAWN, f, TWEAK_KERNEL_VMA, sizeof(*req)) == -TWEAK_ERR_FAULT);
    req->version = 2;
    CHECK(SYS3(TWEAK_SYS_PROCESS_SPAWN, f, req, sizeof(*req)) == -TWEAK_ERR_INVAL);
    fill_spawn(req, strs, sizeof(args) - 1, 0, "x");
    req->flags = 1;
    CHECK(SYS3(TWEAK_SYS_PROCESS_SPAWN, f, req, sizeof(*req)) == -TWEAK_ERR_INVAL);
    fill_spawn(req, strs, sizeof(args) - 1, 0, "");
    CHECK(SYS3(TWEAK_SYS_PROCESS_SPAWN, f, req, sizeof(*req)) == -TWEAK_ERR_INVAL); /* empty name */
    fill_spawn(req, strs, sizeof(args) - 1, 0, "bad\x01");
    CHECK(SYS3(TWEAK_SYS_PROCESS_SPAWN, f, req, sizeof(*req)) == -TWEAK_ERR_INVAL);
    fill_spawn(req, strs, 3, 0, "x"); /* "hel" without its NUL */
    CHECK(SYS3(TWEAK_SYS_PROCESS_SPAWN, f, req, sizeof(*req)) == -TWEAK_ERR_INVAL);
    fill_spawn(req, strs, TWEAK_SPAWN_STRINGS_MAX, 1, "x");
    CHECK(SYS3(TWEAK_SYS_PROCESS_SPAWN, f, req, sizeof(*req)) == -TWEAK_ERR_INVAL);
    memset(strs, 0, 300);
    fill_spawn(req, strs, 300, 0, "x"); /* 300 empty arguments */
    CHECK(SYS3(TWEAK_SYS_PROCESS_SPAWN, f, req, sizeof(*req)) == -TWEAK_ERR_INVAL);
    fill_spawn(req, (u8 *)(uptr)TWEAK_KERNEL_VMA, 4, 0, "x");
    CHECK(SYS3(TWEAK_SYS_PROCESS_SPAWN, f, req, sizeof(*req)) == -TWEAK_ERR_FAULT);
    memcpy(strs, args, sizeof(args) - 1);
    fill_spawn(req, strs, sizeof(args) - 1, 0, "x");
    req->nhandles = 9;
    CHECK(SYS3(TWEAK_SYS_PROCESS_SPAWN, f, req, sizeof(*req)) == -TWEAK_ERR_INVAL);
    req->nhandles = 1;
    req->handles[0] = 0x7777;
    CHECK(SYS3(TWEAK_SYS_PROCESS_SPAWN, f, req, sizeof(*req)) == -TWEAK_ERR_BADH);
    req->handles[0] = f;
    req->rights[0] = HANDLE_RIGHT_WRITE; /* wider than the file handle */
    CHECK(SYS3(TWEAK_SYS_PROCESS_SPAWN, f, req, sizeof(*req)) == -TWEAK_ERR_PERM);
    req->nhandles = 0;
    CHECK(SYS3(TWEAK_SYS_PROCESS_SPAWN, 0x7777, req, sizeof(*req)) == -TWEAK_ERR_BADH);
    /* Not an executable / not ours. */
    i64 txt = fs_open(p, ub, "Games/Tweak Test/Data/readme.txt");
    i64 exe = fs_open(p, ub, "Games/Tweak Test/Hello World.exe");
    CHECK(SYS3(TWEAK_SYS_PROCESS_SPAWN, txt, req, sizeof(*req)) == -TWEAK_ERR_INVAL);
    CHECK(SYS3(TWEAK_SYS_PROCESS_SPAWN, exe, req, sizeof(*req)) == -TWEAK_ERR_INVAL);
    CHECK(proc_records_live() == 1 && thread_records_live() == 1);
    /* A RAM file holding an ELF works too. */
    i64 rf = SYS2(TWEAK_SYS_FILE_CREATE, 0, 65536);
    u8 *src = ubuf(p, 65536);
    memcpy(src, g_hello.data, g_hello.size);
    CHECK(SYS4(TWEAK_SYS_FILE_WRITE, rf, src, g_hello.size, 0) == (i64)g_hello.size);
    h = SYS3(TWEAK_SYS_PROCESS_SPAWN, rf, req, sizeof(*req));
    CHECK(h > 0 && SYS2(TWEAK_SYS_PROCESS_TERMINATE, h, 0) == 0 && SYS1(TWEAK_SYS_CLOSE, h) == 0);
    /* A 32-bit ELF is NOTSUP. */
    src[4] = 1;
    CHECK(SYS4(TWEAK_SYS_FILE_WRITE, rf, src, 8, 0) == 8);
    CHECK(SYS3(TWEAK_SYS_PROCESS_SPAWN, rf, req, sizeof(*req)) == -TWEAK_ERR_NOTSUP);

    /* Allocation failure anywhere in spawn leaks nothing. */
    req->nhandles = 1;
    req->handles[0] = txt;
    req->rights[0] = 0;
    int failures = 0;
    for (long budget = 0; budget < 340; budget += 3) {
        long before = sim_live;
        sim_budget = budget;
        h = SYS3(TWEAK_SYS_PROCESS_SPAWN, f, req, sizeof(*req));
        sim_budget = -1;
        if (h > 0) {
            CHECK(SYS2(TWEAK_SYS_PROCESS_TERMINATE, h, 0) == 0 && SYS1(TWEAK_SYS_CLOSE, h) == 0);
        } else {
            failures++;
            CHECK(h == -TWEAK_ERR_NOMEM);
        }
        CHECK(sim_live == before && proc_records_live() == 1 && thread_records_live() == 1 &&
              file_live_count() == 4);
    }
    CHECK(failures > 1); /* fewer with demand-zero commits */
    CHECK(SYS1(TWEAK_SYS_CLOSE, f) == 0 && SYS1(TWEAK_SYS_CLOSE, txt) == 0 && SYS1(TWEAK_SYS_CLOSE, exe) == 0 &&
          SYS1(TWEAK_SYS_CLOSE, rf) == 0);
    reset_world("sys-spawn");
}

static void test_sys_pipe(void) {
    Process *p = start("m8-pipe");
    i64 *ids = (i64 *)ubuf(p, 4096);
    u8 *buf = ubuf(p, 2 * TWEAK_PIPE_BYTES + 4096);
    CHECK(SYS1(TWEAK_SYS_PIPE_CREATE, ids) == 0);
    i64 rd = ids[0], wr = ids[1];
    CHECK((SYS1(TWEAK_SYS_HANDLE_INFO, rd) >> 32) == HANDLE_PIPE);
    CHECK(SYS1(TWEAK_SYS_PIPE_CREATE, TWEAK_KERNEL_VMA) == -TWEAK_ERR_FAULT);
    /* Wrong ends and rights. */
    CHECK(SYS3(TWEAK_SYS_PIPE_WRITE, rd, buf, 1) == -TWEAK_ERR_PERM);
    CHECK(SYS3(TWEAK_SYS_PIPE_READ, wr, buf, 1) == -TWEAK_ERR_PERM);
    CHECK(SYS3(TWEAK_SYS_PIPE_READ, 0x7777, buf, 1) == -TWEAK_ERR_BADH);
    /* Empty: AGAIN, read end unsignaled, write end signaled. */
    CHECK(SYS3(TWEAK_SYS_PIPE_READ, rd, buf, 16) == -TWEAK_ERR_AGAIN);
    CHECK(SYS2(TWEAK_SYS_WAIT_ONE, rd, 0) == TWEAK_WAIT_TIMEOUT && SYS2(TWEAK_SYS_WAIT_ONE, wr, 0) == 0);
    /* Fill with a wrapping pattern, read it back across the wrap. */
    for (u32 i = 0; i < 2 * TWEAK_PIPE_BYTES; i++) buf[i] = (u8)(i * 13 + 1);
    CHECK(SYS3(TWEAK_SYS_PIPE_WRITE, wr, buf, 1000) == 1000);
    CHECK(SYS2(TWEAK_SYS_WAIT_ONE, rd, 0) == 0);
    u8 *out = buf + 2 * TWEAK_PIPE_BYTES;
    CHECK(SYS3(TWEAK_SYS_PIPE_READ, rd, out, 600) == 600 && out[0] == buf[0] && out[599] == buf[599]);
    CHECK(SYS3(TWEAK_SYS_PIPE_WRITE, wr, buf + 1000, 2 * TWEAK_PIPE_BYTES) == TWEAK_PIPE_BYTES - 400); /* partial */
    CHECK(SYS3(TWEAK_SYS_PIPE_WRITE, wr, buf, 1) == -TWEAK_ERR_AGAIN);
    CHECK(SYS2(TWEAK_SYS_WAIT_ONE, wr, 0) == TWEAK_WAIT_TIMEOUT); /* full */
    int same = 1;
    u32 got = 0;
    while (got < TWEAK_PIPE_BYTES) {
        i64 n = SYS3(TWEAK_SYS_PIPE_READ, rd, out, 3000);
        if (n <= 0) break;
        for (i64 i = 0; i < n; i++) same &= out[i] == buf[600 + got + (u32)i];
        got += (u32)n;
    }
    CHECK(same && got == TWEAK_PIPE_BYTES);
    CHECK(SYS3(TWEAK_SYS_PIPE_READ, rd, TWEAK_KERNEL_VMA, 1) == -TWEAK_ERR_FAULT); /* checked before state */
    CHECK(SYS3(TWEAK_SYS_PIPE_WRITE, wr, buf, 5) == 5);
    CHECK(SYS3(TWEAK_SYS_PIPE_READ, rd, TWEAK_KERNEL_VMA, 5) == -TWEAK_ERR_FAULT);
    CHECK(SYS3(TWEAK_SYS_PIPE_READ, rd, out, 0) == 0);
    CHECK(SYS3(TWEAK_SYS_PIPE_WRITE, wr, TWEAK_KERNEL_VMA, 5) == -TWEAK_ERR_FAULT);
    /* A duplicate of the write end keeps the pipe writable after a close. */
    i64 wr2 = SYS3(TWEAK_SYS_HANDLE_DUP, wr, HANDLE_RIGHT_WRITE, 0);
    CHECK(wr2 > 0 && SYS1(TWEAK_SYS_CLOSE, wr) == 0);
    CHECK(SYS3(TWEAK_SYS_PIPE_READ, rd, out, 5) == 5); /* buffered data survives */
    CHECK(SYS3(TWEAK_SYS_PIPE_READ, rd, out, 5) == -TWEAK_ERR_AGAIN);
    CHECK(SYS1(TWEAK_SYS_CLOSE, wr2) == 0);
    CHECK(SYS2(TWEAK_SYS_WAIT_ONE, rd, 0) == 0 && SYS3(TWEAK_SYS_PIPE_READ, rd, out, 5) == 0); /* EOF */
    CHECK(SYS1(TWEAK_SYS_CLOSE, rd) == 0 && pipe_live_count() == 0);
    /* Reader gone: the writer gets STATE and is signaled. */
    CHECK(SYS1(TWEAK_SYS_PIPE_CREATE, ids) == 0);
    CHECK(SYS1(TWEAK_SYS_CLOSE, ids[0]) == 0);
    CHECK(SYS2(TWEAK_SYS_WAIT_ONE, ids[1], 0) == 0 && SYS3(TWEAK_SYS_PIPE_WRITE, ids[1], buf, 1) == -TWEAK_ERR_STATE);
    CHECK(SYS1(TWEAK_SYS_CLOSE, ids[1]) == 0 && pipe_live_count() == 0);
    /* Pool exhaustion, then recovery (the handle table limit grows first). */
    CHECK(SYS1(TWEAK_SYS_HANDLE_LIMIT, 4 * PIPE_CAP) >= 16);
    int made = 0;
    i64 all[2 * PIPE_CAP];
    while (made < PIPE_CAP + 1 && SYS1(TWEAK_SYS_PIPE_CREATE, ids) == 0) {
        all[2 * made] = ids[0];
        all[2 * made + 1] = ids[1];
        made++;
    }
    CHECK(made == PIPE_CAP && SYS1(TWEAK_SYS_PIPE_CREATE, ids) == -TWEAK_ERR_NOMEM);
    for (int i = 0; i < 2 * made; i++) SYS1(TWEAK_SYS_CLOSE, all[i]);
    CHECK(pipe_live_count() == 0);
    /* A blocked reader is woken by a write from another process. */
    CHECK(SYS1(TWEAK_SYS_PIPE_CREATE, ids) == 0);
    Process *q = proc_create("m8-writer", user_m4_child_elf, user_m4_child_elf_len, 1, -1);
    i64 qwr = SYS3(TWEAK_SYS_HANDLE_DUP, ids[1], HANDLE_RIGHT_WRITE, 0);
    HandleEnt we;
    CHECK(q && handle_get(&p->handles, qwr, &we) == 0 && kobj_ref(we.obj) == 0);
    i64 qh = handle_install(&q->handles, HANDLE_PIPE, 1, 0, we.obj, HANDLE_RIGHT_WRITE);
    u8 *qbuf = ubuf(q, 4096);
    CHECK(qh > 0 && SYS1(TWEAK_SYS_CLOSE, qwr) == 0);
    Thread *me = thread_current();
    CHECK(SYS2(TWEAK_SYS_WAIT_ONE, ids[0], TWEAK_WAIT_INFINITE) == 0 || 1);
    /* The wait above blocked; the scheduler now runs q. */
    CHECK(me->state == PROC_BLOCKED && thread_current()->proc == q);
    CHECK(sys6(TWEAK_SYS_PIPE_WRITE, (u64)qh, (u64)(uptr)qbuf, 3, 0, 0, 0) == 3);
    CHECK(me->state == PROC_READY);
    process_kill(q, 0, TWEAK_EXIT_KILLED, 0);
    reset_world("sys-pipe");
}

static void test_sys_input(void) {
    Process *p = start("m8-input");
    TweakKeyEvent *ev = (TweakKeyEvent *)ubuf(p, 4096);
    CHECK(SYS1(TWEAK_SYS_INPUT_OPEN, 2) == -TWEAK_ERR_NOENT && SYS1(TWEAK_SYS_INPUT_OPEN, 1ULL << 32) == -TWEAK_ERR_NOENT);
    i64 k = SYS1(TWEAK_SYS_INPUT_OPEN, 0);
    CHECK(k > 0 && (SYS1(TWEAK_SYS_HANDLE_INFO, k) & 0xFFFFFFFF) == (HANDLE_RIGHT_READ | HANDLE_RIGHT_WAIT));
    CHECK(SYS3(TWEAK_SYS_INPUT_READ, k, ev, 8) == 0 && SYS2(TWEAK_SYS_WAIT_ONE, k, 0) == TWEAK_WAIT_TIMEOUT);
    input_key(0xE1, 1); /* shift down */
    input_key(0x04, 1); /* a */
    input_key(0x04, 0);
    input_key(0xE1, 0);
    input_key(0, 1); /* ignored */
    CHECK(SYS2(TWEAK_SYS_WAIT_ONE, k, 0) == 0);
    CHECK(SYS3(TWEAK_SYS_INPUT_READ, k, ev, 2) == 2 && ev[0].usage == 0xE1 && ev[1].usage == 0x04 &&
          ev[1].pressed == 1 && ev[1].mods == TWEAK_MOD_SHIFT);
    CHECK(SYS3(TWEAK_SYS_INPUT_READ, k, ev, 8) == 2 && ev[1].mods == 0);
    input_key(0x39, 1); /* caps lock toggles */
    CHECK(SYS3(TWEAK_SYS_INPUT_READ, k, ev, 8) == 1 && (ev[0].mods & TWEAK_MOD_CAPS));
    input_key(0x39, 1);
    CHECK(SYS3(TWEAK_SYS_INPUT_READ, k, ev, 8) == 1 && !(ev[0].mods & TWEAK_MOD_CAPS));
    CHECK(SYS3(TWEAK_SYS_INPUT_READ, k, ev, 0) == -TWEAK_ERR_INVAL);
    CHECK(SYS3(TWEAK_SYS_INPUT_READ, k, ev, INPUT_QUEUE + 1) == -TWEAK_ERR_INVAL);
    input_key(0x05, 1);
    CHECK(SYS3(TWEAK_SYS_INPUT_READ, k, TWEAK_KERNEL_VMA, 1) == -TWEAK_ERR_FAULT && input_pending() == 1);
    /* Overflow drops the newest events, never the oldest. */
    for (u32 i = 0; i < INPUT_QUEUE + 10; i++) input_key((u16)(0x04 + i % 26), 1);
    CHECK(input_pending() == INPUT_QUEUE);
    CHECK(SYS3(TWEAK_SYS_INPUT_READ, k, ev, 1) == 1 && ev[0].usage == 0x05);
    while (SYS3(TWEAK_SYS_INPUT_READ, k, ev, 64) > 0) {
    }
    i64 k2 = SYS3(TWEAK_SYS_HANDLE_DUP, k, HANDLE_RIGHT_WAIT, 0);
    CHECK(k2 > 0 && SYS3(TWEAK_SYS_INPUT_READ, k2, ev, 1) == -TWEAK_ERR_PERM);
    CHECK(SYS1(TWEAK_SYS_CLOSE, k) == 0 && SYS1(TWEAK_SYS_CLOSE, k2) == 0);

    /* M12: the pointer queue. Motion with the same buttons merges; a
     * button change starts a new event; keys and motion stay apart. */
    TweakPointerEvent *pe = (TweakPointerEvent *)ev;
    i64 m = SYS1(TWEAK_SYS_INPUT_OPEN, TWEAK_INPUT_POINTER);
    CHECK(m > 0 && SYS3(TWEAK_SYS_INPUT_READ, m, pe, 4) == 0 && SYS2(TWEAK_SYS_WAIT_ONE, m, 0) == TWEAK_WAIT_TIMEOUT);
    input_pointer(10, -3, 0, 0);
    input_pointer(5, 4, 1, 0);
    input_pointer(0, 0, 0, TWEAK_BUTTON_LEFT);
    input_pointer(1, 1, 0, TWEAK_BUTTON_LEFT | 0x80); /* unknown bits are dropped */
    input_pointer(0, 0, 0, 0);
    CHECK(input_pointer_pending() == 3 && input_pending() == 0 && SYS2(TWEAK_SYS_WAIT_ONE, m, 0) == 0);
    CHECK(SYS3(TWEAK_SYS_INPUT_READ, m, pe, 8) == 3 && pe[0].dx == 15 && pe[0].dy == 1 && pe[0].wheel == 1 &&
          pe[0].buttons == 0 && pe[1].buttons == TWEAK_BUTTON_LEFT && pe[1].dx == 1 && pe[1].dy == 1 &&
          pe[2].buttons == 0 && pe[2].dx == 0);
    input_pointer(0x7FFFFFF0, 0, 0, 0);
    input_pointer(0x7FFFFFF0, 0, 0, 0); /* saturates instead of wrapping */
    CHECK(SYS3(TWEAK_SYS_INPUT_READ, m, pe, 8) == 1 && pe[0].dx == 0x7FFFFFFF);
    for (u32 i = 0; i < INPUT_QUEUE + 5; i++) input_pointer(1, 0, 0, (u8)(i & 1));
    CHECK(input_pointer_pending() == INPUT_QUEUE);
    CHECK(SYS3(TWEAK_SYS_INPUT_READ, m, TWEAK_KERNEL_VMA, 1) == -TWEAK_ERR_FAULT);
    CHECK(SYS3(TWEAK_SYS_INPUT_READ, m, (u8 *)pe + 4096 - 8, 1) == -TWEAK_ERR_FAULT); /* 16 bytes do not fit */
    while (SYS3(TWEAK_SYS_INPUT_READ, m, pe, 64) > 0) {
    }
    CHECK(SYS1(TWEAK_SYS_CLOSE, m) == 0);
    reset_world("sys-input");
}

/* QEMU's usb-kbd configuration descriptor: one boot keyboard interface. */
static const u8 k_kbd_config[] = {
    9, 2, 34, 0, 1, 1, 4, 0xA0, 50,             /* configuration 1 */
    9, 4, 0, 0, 1, 3, 1, 1, 0,                  /* interface 0: HID boot keyboard */
    9, 0x21, 0x01, 0x01, 0, 1, 0x22, 63, 0,     /* HID descriptor */
    7, 5, 0x81, 3, 8, 0, 7,                     /* endpoint 1 IN, interrupt, 8 bytes, 7 */
};

/* A keyboard+mouse combo: a non-HID interface first, an OUT endpoint, an
 * alternate setting, then keyboard and mouse interfaces. */
static const u8 k_combo_config[] = {
    9, 2, 80, 0, 4, 2, 0, 0xA0, 50,
    9, 4, 0, 0, 1, 8, 6, 80, 0,                 /* mass storage: ignored */
    7, 5, 0x82, 2, 0, 2, 0,
    9, 4, 1, 0, 2, 3, 1, 1, 0,                  /* keyboard */
    7, 5, 0x03, 3, 8, 0, 10,                    /* OUT interrupt: skipped */
    7, 5, 0x84, 3, 8, 0, 10,
    9, 4, 1, 1, 1, 3, 1, 2, 0,                  /* alternate setting 1: ignored */
    7, 5, 0x85, 3, 8, 0, 10,
    9, 4, 2, 0, 1, 3, 1, 2, 0,                  /* mouse */
    7, 5, 0x86, 3, 4, 0, 1,
};

/* QEMU's usb-hub: one hub interface with a 1-byte status-change endpoint. */
static const u8 k_hub_config[] = {
    9, 2, 25, 0, 1, 1, 0, 0xE0, 0,
    9, 4, 0, 0, 1, 9, 0, 0, 0,
    7, 5, 0x81, 3, 2, 0, 0xFF,
};

static void test_hub(void) {
    HidIface h[HID_MAX_IFACES];
    CHECK(hid_parse_config(k_hub_config, sizeof(k_hub_config), h, HID_MAX_IFACES) == 1);
    CHECK(h[0].protocol == HID_PROTO_HUB && h[0].ep == 0x81 && h[0].max_packet == 2 && h[0].interval == 0xFF);
    UsbHub hub;
    const u8 hd[9] = {9, 0x29, 8, 0x60, 0, 50, 0, 0, 0xFF}; /* 8 ports, TT think time 3, 100 ms power good */
    CHECK(usb_parse_hub(hd, 9, &hub) == 0 && hub.ports == 8 && hub.think_time == 3 && hub.power_good == 50);
    u8 bad[9];
    memcpy(bad, hd, 9);
    bad[1] = 0x2A; /* a USB 3 hub descriptor */
    CHECK(usb_parse_hub(bad, 9, &hub) == -1);
    memcpy(bad, hd, 9);
    bad[2] = 0;
    CHECK(usb_parse_hub(bad, 9, &hub) == -1);
    bad[2] = 16;
    CHECK(usb_parse_hub(bad, 9, &hub) == -1);
    CHECK(usb_parse_hub(hd, 6, &hub) == -1);
    /* wPortStatus: connected, enabled, powered; low or high speed bits. */
    CHECK(usb_hub_port_speed(0x0103) == 1 && usb_hub_port_speed(0x0303) == 2 && usb_hub_port_speed(0x0503) == 3);
    /* Route strings: one nibble per hub tier below the root port. */
    CHECK(usb_child_route(0, 0, 3) == 0x3 && usb_child_route(0x3, 1, 2) == 0x23 &&
          usb_child_route(0x23, 2, 15) == 0xF23);
    CHECK(usb_child_route(0x12345, 5, 1) == ~0u && usb_child_route(0, 0, 0) == ~0u && usb_child_route(0, 0, 16) == ~0u);
    CHECK(usb_child_route(0x1234, 4, 9) == 0x91234);

    /* A keyboard unplugged with keys down: they are released. */
    Process *p = start("m13-hub");
    TweakKeyEvent *ev = (TweakKeyEvent *)ubuf(p, 4096);
    i64 k = SYS1(TWEAK_SYS_INPUT_OPEN, TWEAK_INPUT_KEYBOARD);
    while (SYS3(TWEAK_SYS_INPUT_READ, k, ev, 64) > 0) {
    }
    HidKeyboard kb;
    memset(&kb, 0, sizeof(kb));
    u8 held[8] = {0x01, 0, 0x16, 0x07, 0, 0, 0, 0}; /* left ctrl + s + d */
    hid_keyboard_report(&kb, held, 8);
    hid_keyboard_release(&kb);
    hid_keyboard_release(&kb); /* nothing more */
    CHECK(SYS3(TWEAK_SYS_INPUT_READ, k, ev, 16) == 6 && ev[3].usage == 0xE0 && !ev[3].pressed && !ev[4].pressed &&
          !ev[5].pressed && ev[5].mods == 0);
    CHECK(SYS1(TWEAK_SYS_CLOSE, k) == 0);
    reset_world("hub");
}


/* M16: a USB 3 stick (QEMU's usb-storage on a super-speed port): one
 * interface, class 8 / SCSI / Bulk-Only, bulk IN 0x81 and OUT 0x02 with
 * SuperSpeed companions. */
static const u8 k_stick_config[] = {
    9, 2, 44, 0, 1, 1, 0, 0x80, 50,
    9, 4, 0, 0, 2, 8, 6, 0x50, 0,
    7, 5, 0x81, 2, 0x00, 0x04, 0,
    6, 48, 3, 0, 0, 0,
    7, 5, 0x02, 2, 0x00, 0x04, 0,
    6, 48, 15, 0, 0, 0,
};

static void test_usbstor(void) {
    UsbStorageIface s;
    CHECK(usb_parse_storage(k_stick_config, sizeof(k_stick_config), &s) == 1);
    CHECK(s.config == 1 && s.iface == 0 && s.ep_in == 0x81 && s.ep_out == 0x02);
    CHECK(s.mps_in == 1024 && s.mps_out == 1024 && s.burst_in == 3 && s.burst_out == 15);
    /* Not storage: a hub, a CD-ROM-ish subclass, UAS (protocol 0x62). */
    CHECK(usb_parse_storage(k_hub_config, sizeof(k_hub_config), &s) == 0);
    u8 c[sizeof(k_stick_config)];
    memcpy(c, k_stick_config, sizeof(c));
    c[9 + 6] = 2;
    CHECK(usb_parse_storage(c, sizeof(c), &s) == 0);
    memcpy(c, k_stick_config, sizeof(c));
    c[9 + 7] = 0x62;
    CHECK(usb_parse_storage(c, sizeof(c), &s) == 0);
    memcpy(c, k_stick_config, sizeof(c));
    c[18 + 3] = 3; /* the IN endpoint is interrupt, not bulk */
    CHECK(usb_parse_storage(c, sizeof(c), &s) == 0);
    memcpy(c, k_stick_config, sizeof(c));
    c[18] = 40; /* a descriptor runs past the end */
    CHECK(usb_parse_storage(c, sizeof(c), &s) == -1);

    /* CBW/CSW. */
    u8 cbw[31], cdb[16];
    u8 n = scsi_rw(cdb, 0, 0x12345678, 128);
    CHECK(n == 10 && cdb[0] == 0x28 && cdb[2] == 0x12 && cdb[5] == 0x78 && cdb[7] == 0 && cdb[8] == 128);
    usbstor_cbw(cbw, 7, 65536, 1, 0, cdb, n);
    CHECK(cbw[0] == 'U' && cbw[1] == 'S' && cbw[2] == 'B' && cbw[3] == 'C' && cbw[4] == 7 && cbw[10] == 1);
    CHECK(cbw[12] == 0x80 && cbw[14] == 10 && cbw[15] == 0x28);
    u8 csw[13] = {'U', 'S', 'B', 'S', 7, 0, 0, 0, 0x10, 0, 0, 0, 0};
    u32 residue = 0;
    CHECK(usbstor_csw(csw, 13, 7, &residue) == 0 && residue == 16);
    CHECK(usbstor_csw(csw, 13, 8, &residue) == -1 && usbstor_csw(csw, 12, 7, &residue) == -1);
    csw[12] = 1;
    CHECK(usbstor_csw(csw, 13, 7, &residue) == 1);
    csw[12] = 3;
    CHECK(usbstor_csw(csw, 13, 7, &residue) == -1);
    csw[12] = 0;
    csw[3] = 'X';
    CHECK(usbstor_csw(csw, 13, 7, &residue) == -1);
    /* Large disks need READ/WRITE(16). */
    n = scsi_rw(cdb, 1, 0x100000000ull, 8);
    CHECK(n == 16 && cdb[0] == 0x8A && cdb[5] == 1 && cdb[13] == 8);

    /* Capacity: a 225 MiB stick; then one too big for READ CAPACITY(10). */
    u64 blocks = 0;
    u32 bs = 0;
    const u8 cap10[8] = {0, 7, 0x0B, 0xFF, 0, 0, 2, 0};
    CHECK(scsi_capacity10(cap10, 8, &blocks, &bs) == 0 && blocks == 0x70C00 && bs == 512);
    const u8 big10[8] = {0xFF, 0xFF, 0xFF, 0xFF, 0, 0, 2, 0};
    CHECK(scsi_capacity10(big10, 8, &blocks, &bs) == 1);
    u8 cap16[32] = {0, 0, 0, 1, 0, 0, 0, 0xFF, 0, 0, 0x10, 0};
    CHECK(scsi_capacity16(cap16, 32, &blocks, &bs) == 0 && blocks == 0x100000100ull && bs == 4096);
    CHECK(scsi_capacity10(cap10, 7, &blocks, &bs) == -1);
    const u8 sense[18] = {0x70, 0, 6};
    CHECK(scsi_sense_key(sense, 18) == 6 && scsi_sense_key(sense, 2) == -1);
    const u8 dsense[8] = {0x72, 2};
    CHECK(scsi_sense_key(dsense, 8) == 2);
}


/* Ventoy: VentoyOsParam and the image location data, as Ventoy lays them
 * out (packed), and the image-to-disk sector mapping. */
static void put32le(u8 *p, u32 v) {
    for (int i = 0; i < 4; i++) p[i] = (u8)(v >> (8 * i));
}
static void put64le(u8 *p, u64 v) {
    for (int i = 0; i < 8; i++) p[i] = (u8)(v >> (8 * i));
}

static void test_ventoy(void) {
    static const u8 guid[16] = VTOY_GUID_BYTES;
    u8 param[512];
    memset(param, 0, sizeof(param));
    memcpy(param, guid, 16);
    for (int i = 0; i < 16; i++) param[17 + i] = (u8)(0xA0 + i);
    put64le(param + 33, 64ull << 30);
    memcpy(param + 45, "/TweakOS/tweakos-usb.img", 24);
    put64le(param + 429, 225ull << 20);
    u8 sum = 0;
    for (int i = 0; i < 512; i++) sum = (u8)(sum + param[i]);
    param[16] = (u8)(0x100 - sum);
    u8 loc[28 + 3 * 16];
    memcpy(loc, guid, 16);
    put32le(loc + 16, 2048);
    put32le(loc + 20, 512);
    put32le(loc + 24, 3);
    /* image sectors 0-9 at disk 1000, 10-19 at disk 5000, 20-29 at disk 100 */
    const u32 starts[3] = {0, 10, 20};
    const u64 disk[3] = {1000, 5000, 100};
    for (int i = 0; i < 3; i++) {
        put32le(loc + 28 + 16 * i, 10);
        put32le(loc + 28 + 16 * i + 4, starts[i]);
        put64le(loc + 28 + 16 * i + 8, disk[i]);
    }
    TweakVentoy v;
    const VtoyRegion *r = 0;
    CHECK(vtoy_parse(param, 512, loc, sizeof(loc), &v, &r) == 0 && v.present == VTOY_MODE_DISK);
    CHECK(v.region_count == 3 && v.image_sector_size == 2048 && v.disk_sector_size == 512);
    CHECK(v.image_size == (225ull << 20) && v.disk_size == (64ull << 30) && v.disk_guid[0] == 0xA0 && v.disk_guid[15] == 0xAF);
    CHECK(strcmp(v.image_path, "/TweakOS/tweakos-usb.img") == 0);
    /* byte 0 -> disk 1000; image sector 1 (2048 B) = 4 disk sectors on */
    CHECK(vtoy_disk_sector(&v, r, 0) == 1000 && vtoy_disk_sector(&v, r, 512) == 1001 && vtoy_disk_sector(&v, r, 2048) == 1004);
    CHECK(vtoy_disk_sector(&v, r, 10ull * 2048) == 5000 && vtoy_disk_sector(&v, r, 29ull * 2048 + 1536) == 100 + 9 * 4 + 3);
    CHECK(vtoy_disk_sector(&v, r, 30ull * 2048) == ~0ull);
    /* refused: wrong checksum, wrong GUID, missing or bad location data */
    param[100] ^= 1;
    CHECK(vtoy_parse(param, 512, loc, sizeof(loc), &v, &r) == -2);
    param[100] ^= 1;
    param[0] ^= 1;
    CHECK(vtoy_parse(param, 512, loc, sizeof(loc), &v, &r) == -1);
    param[0] ^= 1;
    CHECK(vtoy_parse(param, 512, 0, 0, &v, &r) == -3);
    put32le(loc + 24, 4); /* more regions than the data holds */
    CHECK(vtoy_parse(param, 512, loc, sizeof(loc), &v, &r) == -4);
    put32le(loc + 24, 3);
    put32le(loc + 20, 4096);
    CHECK(vtoy_parse(param, 512, loc, sizeof(loc), &v, &r) == -4);
}

static void test_hid(void) {
    HidIface h[HID_MAX_IFACES];
    CHECK(hid_parse_config(k_kbd_config, sizeof(k_kbd_config), h, HID_MAX_IFACES) == 1);
    CHECK(h[0].config == 1 && h[0].iface == 0 && h[0].protocol == HID_PROTO_KEYBOARD && h[0].ep == 0x81 &&
          h[0].max_packet == 8 && h[0].interval == 7);
    CHECK(hid_parse_config(k_combo_config, sizeof(k_combo_config), h, HID_MAX_IFACES) == 2);
    CHECK(h[0].config == 2 && h[0].iface == 1 && h[0].protocol == HID_PROTO_KEYBOARD && h[0].ep == 0x84 &&
          h[1].iface == 2 && h[1].protocol == HID_PROTO_MOUSE && h[1].ep == 0x86 && h[1].max_packet == 4 &&
          h[1].interval == 1);
    CHECK(hid_parse_config(k_combo_config, sizeof(k_combo_config), h, 1) == 1); /* room for one */
    /* Malformed: wrong type, zero-length descriptor (would loop), a
     * descriptor running past the end, a short interface. */
    u8 bad[sizeof(k_combo_config)];
    memcpy(bad, k_kbd_config, sizeof(k_kbd_config));
    bad[1] = 1;
    CHECK(hid_parse_config(bad, sizeof(k_kbd_config), h, 4) == -1);
    memcpy(bad, k_kbd_config, sizeof(k_kbd_config));
    bad[9] = 0;
    CHECK(hid_parse_config(bad, sizeof(k_kbd_config), h, 4) == -1);
    memcpy(bad, k_kbd_config, sizeof(k_kbd_config));
    bad[27] = 40;
    CHECK(hid_parse_config(bad, sizeof(k_kbd_config), h, 4) == -1);
    memcpy(bad, k_kbd_config, sizeof(k_kbd_config));
    bad[9] = 5;
    CHECK(hid_parse_config(bad, sizeof(k_kbd_config), h, 4) == -1);
    CHECK(hid_parse_config(k_kbd_config, 8, h, 4) == -1);
    /* wTotalLength shorter than the buffer: the rest is ignored. */
    CHECK(hid_parse_config(k_kbd_config, sizeof(k_kbd_config), h, 4) == 1);
    memcpy(bad, k_kbd_config, sizeof(k_kbd_config));
    bad[2] = 27; /* stops before the endpoint */
    CHECK(hid_parse_config(bad, sizeof(k_kbd_config), h, 4) == 0);
    /* Fuzz: random mutations never read outside the buffer (ASan) and
     * never report an endpoint that is not interrupt IN. */
    u32 rng = 99;
    int ok = 1;
    for (int iter = 0; iter < 20000; iter++) {
        u32 len = sizeof(k_combo_config);
        memcpy(bad, k_combo_config, len);
        for (int m = 0; m < 1 + iter % 6; m++) {
            rng = rng * 1103515245u + 12345u;
            bad[(rng >> 8) % len] = (u8)(rng >> 20);
        }
        rng = rng * 1103515245u + 12345u;
        u32 cut = (rng >> 8) % (len + 1);
        int n = hid_parse_config(bad, cut, h, HID_MAX_IFACES);
        for (int i = 0; i < n; i++) ok &= (h[i].ep & 0x80) && (h[i].ep & 15) && h[i].max_packet && h[i].max_packet < 2048;
        ok &= n >= -1 && n <= HID_MAX_IFACES;
    }
    CHECK(ok);
    /* Intervals: high speed is an exponent; full/low speed frames round down
     * to a power of two microframes, at least 1 ms. */
    CHECK(hid_xhci_interval(3, 4) == 3 && hid_xhci_interval(3, 1) == 0 && hid_xhci_interval(3, 0) == 0 &&
          hid_xhci_interval(3, 40) == 15);
    CHECK(hid_xhci_interval(1, 10) == 6 && hid_xhci_interval(1, 1) == 3 && hid_xhci_interval(2, 255) == 10 &&
          hid_xhci_interval(1, 0) == 3 && hid_xhci_interval(1, 8) == 6);

    /* Reports become input events. */
    Process *p = start("m12-hid");
    TweakKeyEvent *ev = (TweakKeyEvent *)ubuf(p, 4096);
    TweakPointerEvent *pe = (TweakPointerEvent *)ubuf(p, 4096);
    i64 k = SYS1(TWEAK_SYS_INPUT_OPEN, TWEAK_INPUT_KEYBOARD);
    i64 m = SYS1(TWEAK_SYS_INPUT_OPEN, TWEAK_INPUT_POINTER);
    while (SYS3(TWEAK_SYS_INPUT_READ, k, ev, 64) > 0) {
    }
    while (SYS3(TWEAK_SYS_INPUT_READ, m, pe, 64) > 0) {
    }
    HidKeyboard kb;
    memset(&kb, 0, sizeof(kb));
    u8 r1[8] = {0x02, 0, 0x04, 0, 0, 0, 0, 0};       /* left shift + a */
    u8 r2[8] = {0x02, 0, 0x04, 0x05, 0, 0, 0, 0};    /* + b */
    u8 r3[8] = {0x02, 0, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01}; /* rollover: ignored */
    u8 r4[8] = {0, 0, 0x05, 0, 0, 0, 0, 0};          /* shift and a up */
    u8 r5[8] = {0};
    hid_keyboard_report(&kb, r1, 8);
    hid_keyboard_report(&kb, r2, 8);
    hid_keyboard_report(&kb, r3, 8);
    hid_keyboard_report(&kb, r4, 8);
    hid_keyboard_report(&kb, r5, 4); /* short: ignored */
    hid_keyboard_report(&kb, r5, 8);
    CHECK(SYS3(TWEAK_SYS_INPUT_READ, k, ev, 16) == 6);
    CHECK(ev[0].usage == 0xE1 && ev[0].pressed && ev[1].usage == 0x04 && ev[1].pressed &&
          ev[1].mods == TWEAK_MOD_SHIFT && ev[2].usage == 0x05 && ev[2].pressed && ev[3].usage == 0xE1 &&
          !ev[3].pressed && ev[4].usage == 0x04 && !ev[4].pressed && ev[5].usage == 0x05 && !ev[5].pressed &&
          ev[5].mods == 0);
    u8 m1[4] = {0, 10, (u8)-20, 0};
    u8 m2[4] = {1, 0, 0, 0};
    u8 m3[3] = {0, (u8)-128, 127};
    u8 m4[4] = {0x0C, 0, 0, (u8)-1}; /* middle + an unknown button, wheel toward the user */
    hid_mouse_report(m1, 4);
    hid_mouse_report(m2, 4);
    hid_mouse_report(m3, 3);
    hid_mouse_report(m4, 4);
    hid_mouse_report(m4, 2); /* short: ignored */
    CHECK(SYS3(TWEAK_SYS_INPUT_READ, m, pe, 16) == 4);
    CHECK(pe[0].dx == 10 && pe[0].dy == -20 && pe[0].buttons == 0 && pe[1].buttons == TWEAK_BUTTON_LEFT &&
          pe[2].dx == -128 && pe[2].dy == 127 && pe[2].buttons == 0 && pe[3].buttons == TWEAK_BUTTON_MIDDLE &&
          pe[3].wheel == -1);

    /* 0.17.1: report-protocol mice, from their report descriptors. */
    HidMouseLayout ml;
    /* QEMU's usb-mouse: 3 buttons + 5 padding bits, X Y Wheel 8-bit relative. */
    static const u8 qemu_mouse[] = {
        0x05, 0x01, 0x09, 0x02, 0xA1, 0x01, 0x09, 0x01, 0xA1, 0x00, 0x05, 0x09, 0x19, 0x01, 0x29, 0x03,
        0x15, 0x00, 0x25, 0x01, 0x95, 0x03, 0x75, 0x01, 0x81, 0x02, 0x95, 0x01, 0x75, 0x05, 0x81, 0x01,
        0x05, 0x01, 0x09, 0x30, 0x09, 0x31, 0x09, 0x38, 0x15, 0x81, 0x25, 0x7F, 0x75, 0x08, 0x95, 0x03,
        0x81, 0x06, 0xC0, 0xC0};
    CHECK(hid_parse_mouse_layout(qemu_mouse, sizeof(qemu_mouse), &ml) == 0);
    CHECK(ml.report_id == 0 && ml.buttons == 3 && ml.buttons_bit == 0 && ml.x_bit == 8 && ml.x_size == 8 &&
          ml.y_bit == 16 && ml.wheel_bit == 24 && ml.wheel_size == 8 && ml.bytes == 4);
    /* A gaming mouse: report ID 1, 5 buttons, 16-bit X/Y, 8-bit wheel, then
     * a consumer-control report (ID 2) that must not confuse it. */
    static const u8 gaming[] = {
        0x05, 0x01, 0x09, 0x02, 0xA1, 0x01, 0x85, 0x01, 0x09, 0x01, 0xA1, 0x00, 0x05, 0x09, 0x19, 0x01,
        0x29, 0x05, 0x15, 0x00, 0x25, 0x01, 0x95, 0x05, 0x75, 0x01, 0x81, 0x02, 0x95, 0x01, 0x75, 0x03,
        0x81, 0x01, 0x05, 0x01, 0x16, 0x01, 0x80, 0x26, 0xFF, 0x7F, 0x75, 0x10, 0x95, 0x02, 0x09, 0x30,
        0x09, 0x31, 0x81, 0x06, 0x15, 0x81, 0x25, 0x7F, 0x75, 0x08, 0x95, 0x01, 0x09, 0x38, 0x81, 0x06,
        0xC0, 0xC0,
        0x05, 0x0C, 0x09, 0x01, 0xA1, 0x01, 0x85, 0x02, 0x19, 0x00, 0x2A, 0x3C, 0x02, 0x15, 0x00, 0x26,
        0x3C, 0x02, 0x95, 0x01, 0x75, 0x10, 0x81, 0x00, 0xC0};
    CHECK(hid_parse_mouse_layout(gaming, sizeof(gaming), &ml) == 0);
    CHECK(ml.report_id == 1 && ml.buttons == 5 && ml.buttons_bit == 0 && ml.x_bit == 8 && ml.x_size == 16 &&
          ml.y_bit == 24 && ml.y_size == 16 && ml.wheel_bit == 40 && ml.wheel_size == 8 && ml.bytes == 6);
    u8 g1[7] = {1, 0x01, 0x2C, 0x01, 0x18, 0xFC, 0x01}; /* left, dx 300, dy -1000, wheel up */
    u8 g2[7] = {2, 0x01, 0x2C, 0x01, 0x18, 0xFC, 0x01}; /* another report ID: ignored */
    u8 g3[4] = {1, 0x02, 0x05, 0x00};                    /* too short: ignored */
    hid_mouse_report_layout(&ml, g1, 7);
    hid_mouse_report_layout(&ml, g2, 7);
    hid_mouse_report_layout(&ml, g3, 4);
    CHECK(SYS3(TWEAK_SYS_INPUT_READ, m, pe, 16) == 1);
    CHECK(pe[0].dx == 300 && pe[0].dy == -1000 && pe[0].wheel == 1 && pe[0].buttons == TWEAK_BUTTON_LEFT);
    /* QEMU layout decode: right button, dx -5, dy 7, wheel -1. */
    CHECK(hid_parse_mouse_layout(qemu_mouse, sizeof(qemu_mouse), &ml) == 0);
    u8 q1[4] = {0x02, (u8)-5, 7, 0xFF};
    hid_mouse_report_layout(&ml, q1, 4);
    CHECK(SYS3(TWEAK_SYS_INPUT_READ, m, pe, 16) == 1);
    CHECK(pe[0].dx == -5 && pe[0].dy == 7 && pe[0].wheel == -1 && pe[0].buttons == TWEAK_BUTTON_RIGHT);
    /* 0.20.2: QEMU's usb-tablet (a VM's VNC pointer): 3 buttons, X and Y
     * absolute 16-bit 0..0x7FFF, wheel 8-bit relative. Its reports are
     * positions, scaled to 0..TWEAK_POINTER_ABS_MAX. */
    static const u8 qemu_tablet[] = {
        0x05, 0x01, 0x09, 0x02, 0xA1, 0x01, 0x09, 0x01, 0xA1, 0x00, 0x05, 0x09, 0x19, 0x01, 0x29, 0x03,
        0x15, 0x00, 0x25, 0x01, 0x95, 0x03, 0x75, 0x01, 0x81, 0x02, 0x95, 0x01, 0x75, 0x05, 0x81, 0x01,
        0x05, 0x01, 0x09, 0x30, 0x09, 0x31, 0x15, 0x00, 0x26, 0xFF, 0x7F, 0x35, 0x00, 0x46, 0xFF, 0x7F,
        0x75, 0x10, 0x95, 0x02, 0x81, 0x02, 0x05, 0x01, 0x09, 0x38, 0x15, 0x81, 0x25, 0x7F, 0x35, 0x00,
        0x45, 0x00, 0x75, 0x08, 0x95, 0x01, 0x81, 0x06, 0xC0, 0xC0};
    CHECK(hid_parse_mouse_layout(qemu_tablet, sizeof(qemu_tablet), &ml) == 0);
    CHECK(ml.absolute == 1 && ml.buttons == 3 && ml.x_bit == 8 && ml.x_size == 16 && ml.y_bit == 24 &&
          ml.y_size == 16 && ml.x_min == 0 && ml.x_max == 0x7FFF && ml.y_max == 0x7FFF && ml.wheel_bit == 40 &&
          ml.wheel_size == 8 && ml.bytes == 6);
    u8 t1[6] = {0x01, 0x00, 0x40, 0xFF, 0x1F, 0x00}; /* left, x 0x4000, y 0x1FFF */
    u8 t2[6] = {0x01, 0xFF, 0x7F, 0x00, 0x00, 0x00}; /* same buttons: replaces the pending position */
    u8 t3[6] = {0x00, 0x00, 0x00, 0x00, 0x00, 0xFF}; /* released at 0,0, wheel toward the user */
    hid_mouse_report_layout(&ml, t1, 6);
    CHECK(SYS3(TWEAK_SYS_INPUT_READ, m, pe, 16) == 1);
    CHECK(pe[0].flags == TWEAK_POINTER_ABSOLUTE && pe[0].dx == 0x4000 && pe[0].dy == 0x1FFF &&
          pe[0].buttons == TWEAK_BUTTON_LEFT);
    hid_mouse_report_layout(&ml, t1, 6);
    hid_mouse_report_layout(&ml, t2, 6);
    hid_mouse_report_layout(&ml, t3, 6);
    input_pointer(3, 4, 0, 0); /* relative motion never merges into a position */
    CHECK(SYS3(TWEAK_SYS_INPUT_READ, m, pe, 16) == 3);
    CHECK(pe[0].flags == TWEAK_POINTER_ABSOLUTE && pe[0].dx == TWEAK_POINTER_ABS_MAX && pe[0].dy == 0 &&
          pe[1].flags == TWEAK_POINTER_ABSOLUTE && pe[1].dx == 0 && pe[1].buttons == 0 && pe[1].wheel == -1 &&
          pe[2].flags == 0 && pe[2].dx == 3 && pe[2].dy == 4);
    CHECK(hid_abs_scale(0, 0, 0x7FFF) == 0 && hid_abs_scale(0x7FFF, 0, 0x7FFF) == TWEAK_POINTER_ABS_MAX &&
          hid_abs_scale(2048, 0, 4095) == 16388 && hid_abs_scale(-5, 0, 100) == 0 &&
          hid_abs_scale(500, -100, 100) == TWEAK_POINTER_ABS_MAX && hid_abs_scale(0, -100, 100) == 16384);
    /* An absolute axis without a range is refused. */
    {
        u8 bad[sizeof(qemu_tablet)];
        memcpy(bad, qemu_tablet, sizeof(bad));
        bad[40] = 0x00; /* logical maximum 0x7F00... */
        bad[39] = 0x26;
        bad[41] = 0x00; /* ... becomes 0: no range */
        CHECK(hid_parse_mouse_layout(bad, sizeof(bad), &ml) == -1);
    }
    /* A keyboard descriptor (no X/Y), truncated and empty descriptors. */
    static const u8 kbd_desc[] = {0x05, 0x01, 0x09, 0x06, 0xA1, 0x01, 0x05, 0x07, 0x19, 0xE0, 0x29, 0xE7,
                                  0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x08, 0x81, 0x02, 0xC0};
    CHECK(hid_parse_mouse_layout(kbd_desc, sizeof(kbd_desc), &ml) == -1);
    CHECK(hid_parse_mouse_layout(qemu_mouse, 33, &ml) == -1);
    CHECK(hid_parse_mouse_layout(gaming, 37, &ml) == -1);
    CHECK(hid_parse_mouse_layout(qemu_mouse, 0, &ml) == -1);
    /* Fuzz: mutated descriptors never crash, and any layout they give
     * stays inside the report it describes. */
    srand(12);
    for (int round = 0; round < 20000; round++) {
        u8 d[sizeof(gaming)];
        memcpy(d, gaming, sizeof(d));
        for (int k2 = rand() % 6; k2 >= 0; k2--) d[rand() % sizeof(d)] = (u8)rand();
        u32 dl = (u32)(rand() % (int)sizeof(d) + 1);
        if (hid_parse_mouse_layout(d, dl, &ml) == 0) {
            CHECK((u32)ml.x_bit + ml.x_size <= (u32)ml.bytes * 8 && (u32)ml.y_bit + ml.y_size <= (u32)ml.bytes * 8);
            u8 rep[64];
            memset(rep, 0x5A, sizeof(rep));
            rep[0] = ml.report_id;
            hid_mouse_report_layout(&ml, rep, (u32)(rand() % 64));
        }
    }
    while (SYS3(TWEAK_SYS_INPUT_READ, m, pe, 64) > 0) {
    }
    /* The HID descriptor in a configuration gives the report length. */
    static const u8 cfg[] = {9, 2, 34, 0, 1, 1, 0, 0xA0, 50,
                             9, 4, 0, 0, 1, 3, 1, 2, 0,
                             9, 0x21, 0x11, 0x01, 0, 1, 0x22, 52, 0,
                             7, 5, 0x81, 3, 4, 0, 10};
    HidIface hi[2];
    CHECK(hid_parse_config(cfg, sizeof(cfg), hi, 2) == 1 && hi[0].protocol == HID_PROTO_MOUSE &&
          hi[0].report_len == 52 && hi[0].ep == 0x81);
    /* 0.17.1: Num Lock toggles a lock bit (starting off), like Caps Lock. */
    CHECK(input_locks() == 0);
    input_key(0x53, 1);
    input_key(0x53, 0);
    input_key(0x61, 1); /* keypad 9 */
    CHECK(input_locks() == TWEAK_MOD_NUM);
    CHECK(SYS3(TWEAK_SYS_INPUT_READ, k, ev, 16) == 3 && ev[2].usage == 0x61 && ev[2].mods == TWEAK_MOD_NUM);
    input_key(0x53, 1);
    CHECK(input_locks() == 0);
    while (SYS3(TWEAK_SYS_INPUT_READ, k, ev, 16) > 0) {
    }
    input_key(0x61, 0);
    CHECK(SYS1(TWEAK_SYS_CLOSE, k) == 0 && SYS1(TWEAK_SYS_CLOSE, m) == 0);
    reset_world("hid");
}

static void test_sys_display(void) {
    Process *p = start("m8-disp");
    u8 *out = ubuf(p, 4096);
    CHECK(SYS2(TWEAK_SYS_DISPLAY_INFO, out, 32) == -TWEAK_ERR_NOENT);
    CHECK(SYS1(TWEAK_SYS_DISPLAY_MAP, 0) == -TWEAK_ERR_NOENT);
    /* A simulated 64x32 framebuffer in four frames. */
    u64 fbp[4];
    for (int i = 0; i < 4; i++) fbp[i] = pmm_alloc();
    int contiguous = fbp[1] == fbp[0] + 4096 && fbp[2] == fbp[0] + 8192 && fbp[3] == fbp[0] + 12288;
    FbInfo fb = {fbp[0], 4 * 4096, 64, 32, 128, TWEAK_FB_RGB};
    display_init(&fb);
    TweakDisplayInfo di;
    CHECK(SYS2(TWEAK_SYS_DISPLAY_INFO, out, 31) == -TWEAK_ERR_INVAL);
    CHECK(SYS2(TWEAK_SYS_DISPLAY_INFO, out, 32) == 0);
    memcpy(&di, out, sizeof(di));
    CHECK(di.width == 64 && di.height == 32 && di.pitch == 512 && di.format == 2 && di.bytes == 4 * 4096);
    CHECK(SYS1(TWEAK_SYS_DISPLAY_MAP, 1) == -TWEAK_ERR_INVAL);
    if (contiguous) {
        long before = sim_live;
        i64 at = SYS1(TWEAK_SYS_DISPLAY_MAP, 0);
        CHECK(at > 0 && (at & 0xFFFF) == 0 && leaf_prot_of(p, (u64)at) == RW);
        CHECK(upage(p, (u64)at + 4096) == arch_page_pointer(fbp[1], 1));
        TweakVmInfo vi;
        CHECK(SYS3(TWEAK_SYS_VM_QUERY, at, out, 48) == 0);
        memcpy(&vi, out, sizeof(vi));
        CHECK(vi.type == TWEAK_VM_TYPE_DEVICE);
        CHECK(SYS3(TWEAK_SYS_VM_PROTECT, at, 4096, RO) == -TWEAK_ERR_INVAL);
        CHECK(SYS1(TWEAK_SYS_VM_RELEASE, at) == -TWEAK_ERR_INVAL);
        /* Exclusive: another process cannot map it while the owner lives. */
        Process *q = proc_create("m8-other", user_m4_child_elf, user_m4_child_elf_len, 1, -1);
        u64 qat = 0;
        CHECK(q && display_map(q, &qat) == -TWEAK_ERR_STATE);
        /* Owner death releases it without freeing the device frames. */
        process_kill(p, 0, TWEAK_EXIT_KILLED, 0);
        CHECK(sim_frame_used(fbp[0]) && sim_frame_used(fbp[3]));
        CHECK(display_map(q, &qat) == 0);
        process_kill(q, 0, TWEAK_EXIT_KILLED, 0);
        (void)before;
    } else {
        printf("  display: simulated frames not contiguous, mapping cases skipped\n");
    }
    /* A laptop framebuffer far above 4 GiB (seen on real hardware at
     * 0x7e10000000): the session can still map it. */
    FbInfo high = {0x7e10000000ULL, 16 * 4096, 64, 32, 128, TWEAK_FB_RGB};
    display_init(&high);
    Process *h = start("m8-highfb");
    i64 hat = SYS1(TWEAK_SYS_DISPLAY_MAP, 0);
    CHECK(hat > 0 && (hat & 0xFFFF) == 0 && leaf_prot_of(h, (u64)hat) == RW);
    process_kill(h, 0, TWEAK_EXIT_KILLED, 0); /* unmapped, never handed to the PMM */
    FbInfo none = {0, 0, 0, 0, 0, TWEAK_FB_NONE};
    display_init(&none);
    for (int i = 0; i < 4; i++) pmm_free(fbp[i]);
    reset_world("sys-display");
}


/* 0.18.0: PCI devices a driver program owns. A simulated config space:
 * device 0 is the screen's GPU, device 1 an idle one with a 16 MiB 32-bit
 * BAR 0, a 256 MiB 64-bit prefetchable BAR 1, an unimplemented BAR 3 and
 * an I/O BAR 5. */
typedef struct {
    u32 cfg[64];
    u32 bar_mask[6]; /* the size bits per BAR dword (0: not implemented) */
} SimPci;
static SimPci g_sim_pci[2];
static u32 sim_pci_read(u8 bus, u8 dev, u8 fn, u8 off) {
    (void)bus, (void)fn;
    return dev < 2 ? g_sim_pci[dev].cfg[off / 4] : 0xFFFFFFFFu;
}
static void sim_pci_write(u8 bus, u8 dev, u8 fn, u8 off, u32 v) {
    (void)bus, (void)fn;
    if (dev >= 2) return;
    SimPci *d = &g_sim_pci[dev];
    if (off >= 0x10 && off < 0x28) {
        const u32 b = (off - 0x10) / 4;
        /* Type bits stay; dword 2 is the upper half of BAR 1 (no type bits). */
        const u32 low = b == 2 ? 0 : (d->cfg[off / 4] & 0xF);
        d->cfg[off / 4] = d->bar_mask[b] ? (v & d->bar_mask[b]) | low : 0;
        return;
    }
    d->cfg[off / 4] = v;
}
static const PciOps g_sim_pci_ops = {sim_pci_read, sim_pci_write};

static void test_pcidev(void) {
    memset(g_sim_pci, 0, sizeof(g_sim_pci));
    for (int i = 0; i < 2; i++) {
        SimPci *d = &g_sim_pci[i];
        d->cfg[0] = i == 0 ? 0x19001002u : 0x2D9810DEu;
        d->cfg[2] = 0x030000A1u;
        d->cfg[0x2C / 4] = 0x14D01462u;
        d->cfg[1] = i == 0 ? 0x7u : 0x0u; /* the idle GPU: memory decoding off */
    }
    SimPci *n = &g_sim_pci[1];
    n->cfg[4] = 0xD8000000u;                 /* BAR0 32-bit */
    n->bar_mask[0] = 0xFF000000u;            /* 16 MiB */
    n->cfg[5] = 0x0000000Cu;                 /* BAR1 64-bit prefetchable at 0x7c00000000 */
    n->cfg[6] = 0x7Cu;
    n->bar_mask[1] = 0xF0000000u;            /* 256 MiB */
    n->bar_mask[2] = 0xFFFFFFFFu;            /* upper half */
    n->cfg[9] = 0xF001u;                     /* BAR5 I/O */
    n->bar_mask[5] = 0xFFFFFF80u;
    pcidev_reset();
    pcidev_set_ops(&g_sim_pci_ops);
    CHECK(pcidev_add(0, 0, 0, 0) == 0 && pcidev_add(0, 1, 0, 1) == 1 && pcidev_add(0, 7, 0, 1) == -1);
    CHECK(pcidev_count() == 2);
    /* Sizing left the BARs and the command register as they were. */
    CHECK(n->cfg[4] == 0xD8000000u && n->cfg[5] == 0x0000000Cu && n->cfg[6] == 0x7Cu && n->cfg[1] == 0);

    Process *p = start("m18-pci");
    TweakPciDevice *info = (TweakPciDevice *)ubuf(p, 4096);
    CHECK(SYS3(TWEAK_SYS_PCI_INFO, 1, info, 127) == -TWEAK_ERR_INVAL);
    CHECK(SYS3(TWEAK_SYS_PCI_INFO, 2, info, 128) == -TWEAK_ERR_NOENT);
    CHECK(SYS3(TWEAK_SYS_PCI_INFO, 1, info, 128) == 0);
    CHECK(info->size == 128 && info->version == 1 && info->dev == 1 && info->vendor == 0x10DE &&
          info->device == 0x2D98 && info->class_code == 3 && info->flags == TWEAK_PCIDEV_CLAIMABLE &&
          info->subsystem_vendor == 0x1462 && info->subsystem_device == 0x14D0 && info->revision == 0xA1);
    CHECK(info->bar_base[0] == 0xD8000000u && info->bar_size[0] == (16u << 20));
    CHECK(info->bar_base[1] == 0x7C00000000ull && info->bar_size[1] == (256u << 20));
    CHECK(info->bar_size[2] == 0 && info->bar_size[3] == 0 && info->bar_size[5] == 0);
    CHECK(SYS3(TWEAK_SYS_PCI_INFO, 0, info, 128) == 0 && info->flags == 0 && info->bar_size[0] == 0);
    /* The screen's GPU can't be claimed; nothing works before a claim. */
    CHECK(SYS1(TWEAK_SYS_PCI_CLAIM, 0) == -TWEAK_ERR_PERM);
    CHECK(SYS2(TWEAK_SYS_PCI_COMMAND, 1, 2) == -TWEAK_ERR_PERM);
    CHECK(SYS4(TWEAK_SYS_PCI_MAP_BAR, 1, 0, 0, 4096) == -TWEAK_ERR_PERM);
    CHECK(SYS1(TWEAK_SYS_PCI_CLAIM, 9) == -TWEAK_ERR_NOENT);
    CHECK(SYS1(TWEAK_SYS_PCI_CLAIM, 1) == 0 && SYS1(TWEAK_SYS_PCI_CLAIM, 1) == 0);
    CHECK(SYS3(TWEAK_SYS_PCI_INFO, 1, info, 128) == 0 &&
          info->flags == (TWEAK_PCIDEV_CLAIMABLE | TWEAK_PCIDEV_CLAIMED | TWEAK_PCIDEV_MINE));
    /* Only the memory and bus-master bits. */
    CHECK(SYS2(TWEAK_SYS_PCI_COMMAND, 1, 0x1) == -TWEAK_ERR_INVAL);
    CHECK(SYS2(TWEAK_SYS_PCI_COMMAND, 1, TWEAK_PCI_CMD_MEMORY | TWEAK_PCI_CMD_MASTER) == 6 && n->cfg[1] == 6);
    CHECK(SYS2(TWEAK_SYS_PCI_COMMAND, 1, TWEAK_PCI_CMD_MEMORY) == 2);
    /* Mapping: page-aligned, inside the BAR, uncached. */
    CHECK(SYS4(TWEAK_SYS_PCI_MAP_BAR, 1, 0, 0, 100) == -TWEAK_ERR_INVAL);
    CHECK(SYS4(TWEAK_SYS_PCI_MAP_BAR, 1, 0, 0x800, 4096) == -TWEAK_ERR_INVAL);
    CHECK(SYS4(TWEAK_SYS_PCI_MAP_BAR, 1, 0, (16u << 20) - 4096, 8192) == -TWEAK_ERR_INVAL);
    CHECK(SYS4(TWEAK_SYS_PCI_MAP_BAR, 1, 3, 0, 4096) == -TWEAK_ERR_NOENT);
    CHECK(SYS4(TWEAK_SYS_PCI_MAP_BAR, 1, 6, 0, 4096) == -TWEAK_ERR_INVAL);
    i64 regs = SYS4(TWEAK_SYS_PCI_MAP_BAR, 1, 0, 0x110000, 0x2000);
    CHECK(regs > 0);
    u64 leaf = 0;
    CHECK(regs > 0 && arch_user_probe(p->cr3, (u64)regs + 4096, &leaf, 0) == 0);
    CHECK((leaf & 0x000FFFFFFFFFF000ull) == 0xD8111000ull && (leaf & TWEAK_VMM_PCD) && (leaf & TWEAK_VMM_PWT) &&
          (leaf & TWEAK_VMM_NX) && (leaf & TWEAK_VMM_USER));
    i64 vram = SYS4(TWEAK_SYS_PCI_MAP_BAR, 1, 1, 0, 4096);
    CHECK(vram > 0 && arch_user_probe(p->cr3, (u64)vram, &leaf, 0) == 0 &&
          (leaf & 0x000FFFFFFFFFF000ull) == 0x7C00000000ull);
    /* 0.18.1: DMA memory. Zeroed, physically contiguous on request, chunks
     * of 2 MiB otherwise, physical addresses readable, freed at exit. */
    long dma_before = sim_live;
    CHECK(SYS2(TWEAK_SYS_DMA_ALLOC, 0, 0) == -TWEAK_ERR_INVAL);
    CHECK(SYS2(TWEAK_SYS_DMA_ALLOC, 100, 0) == -TWEAK_ERR_INVAL);
    CHECK(SYS2(TWEAK_SYS_DMA_ALLOC, 4096, 2) == -TWEAK_ERR_INVAL);
    CHECK(SYS2(TWEAK_SYS_DMA_ALLOC, 257ull << 20, 0) == -TWEAK_ERR_NOMEM);
    i64 dma = SYS2(TWEAK_SYS_DMA_ALLOC, 3 * 4096, TWEAK_DMA_CONTIGUOUS);
    CHECK(dma > 0);
    u64 *phys = (u64 *)ubuf(p, 4096);
    CHECK(SYS3(TWEAK_SYS_DMA_PHYS, dma, phys, 8) == 3);
    CHECK(phys[0] && phys[1] == phys[0] + 4096 && phys[2] == phys[0] + 8192);
    CHECK(dma > 0 && *upage(p, (u64)dma) == 0 && *upage(p, (u64)dma + 3 * 4096 - 1) == 0); /* zeroed, not 0xCD */
    CHECK(dma > 0 && upage(p, (u64)dma + 4096) == arch_page_pointer(phys[1], 1));
    CHECK(SYS3(TWEAK_SYS_DMA_PHYS, dma + 4096, phys, 8) == -TWEAK_ERR_NOENT);
    CHECK(SYS3(TWEAK_SYS_DMA_PHYS, dma, 0x10, 8) == -TWEAK_ERR_FAULT);
    CHECK(SYS3(TWEAK_SYS_DMA_PHYS, dma, phys, 1) == 3); /* returns the size, copies only 1 */
    i64 big = SYS2(TWEAK_SYS_DMA_ALLOC, (2u << 20) + 4096, 0);
    CHECK(big > 0);
    u64 *bphys = (u64 *)ubuf(p, 8192);
    CHECK(SYS3(TWEAK_SYS_DMA_PHYS, big, bphys, 1024) == 513);
    int chunked = 1;
    for (int i = 1; i < 512; i++) chunked &= bphys[i] == bphys[0] + (u64)i * 4096;
    CHECK(chunked);
    CHECK(sim_live >= dma_before + 3 + 513);
    /* 0.20.0: the owner reads configuration space, dword-aligned, < 256. */
    CHECK(SYS2(TWEAK_SYS_PCI_CONFIG_READ, 1, 0) == (i64)n->cfg[0]);
    CHECK(SYS2(TWEAK_SYS_PCI_CONFIG_READ, 1, 4) == (i64)n->cfg[1]);
    CHECK(SYS2(TWEAK_SYS_PCI_CONFIG_READ, 1, 2) == -TWEAK_ERR_INVAL);
    CHECK(SYS2(TWEAK_SYS_PCI_CONFIG_READ, 1, 256) == -TWEAK_ERR_INVAL);
    CHECK(SYS2(TWEAK_SYS_PCI_CONFIG_READ, 9, 0) == -TWEAK_ERR_NOENT);
    /* Another process: info says claimed, claiming fails, no DMA without a device. */
    Process *q = proc_create("m18-other", user_m4_child_elf, user_m4_child_elf_len, 1, -1);
    u32 qcfg = 0;
    CHECK(q && pcidev_config_read(q, 1, 0, &qcfg) < 0);
    u64 qva = 0;
    CHECK(q && pcidev_dma_alloc(q, 4096, 0, &qva) == -TWEAK_ERR_PERM);
    CHECK(q && pcidev_claim(q, 1) == -TWEAK_ERR_STATE);
    TweakPciDevice qi;
    CHECK(pcidev_info(q, 1, &qi) == 0 && qi.flags == (TWEAK_PCIDEV_CLAIMABLE | TWEAK_PCIDEV_CLAIMED));
    /* The owner dies: the command register goes back (decoding off), and
     * the device frames are not handed to the PMM. */
    long frames = sim_live;
    process_kill(p, 0, TWEAK_EXIT_KILLED, 0);
    CHECK(n->cfg[1] == 0 && sim_live <= frames - 516); /* the DMA frames went back */
    CHECK(pcidev_claim(q, 1) == 0);
    process_kill(q, 0, TWEAK_EXIT_KILLED, 0);
    CHECK(n->cfg[1] == 0);
    pcidev_reset();
    reset_world("pcidev");
}

static void watchdog(int sig) {
    (void)sig;
    static const char msg[] = "FAIL: M8 host harness watchdog (hang)\n";
    (void)!write(1, msg, sizeof(msg) - 1);
    _exit(2);
}

int main(int argc, char **argv) {
    if (argc != 6) {
        printf("usage: %s data.img hello init tsh m4child.elf\n", argv[0]);
        return 2;
    }
    signal(SIGALRM, watchdog);
    alarm(300);
    g_disk = slurp(argv[1]);
    g_hello = slurp(argv[2]);
    g_init = slurp(argv[3]);
    g_tsh = slurp(argv[4]);
    g_m4child = slurp(argv[5]);

    test_elf_real();
    test_elf_malformed();
    test_elf_fuzz();
    test_ps2();

    static u8 arena[16 << 20] __attribute__((aligned(16)));
    heap_init(arena, sizeof(arena), sizeof(arena), 0);
    u64 kernel = pmm_alloc();
    memset(arch_page_pointer(kernel, 0), 0, 4096);
    arch_paging_init(kernel);
    arch_paging_use_hhdm();
    input_init();
    g_ramdev.sectors = g_disk.size / 512;
    CHECK(blk_register(&g_ramdev) == 0 && volume_scan(&g_ramdev, 0) == 3);
    g_baseline_frames = sim_live;
    jmp_buf halt;
    sim_halt_jmp = &halt;
    if (setjmp(halt)) {
        printf("FAIL: kernel halted unexpectedly\n");
        failed++;
        printf("M8 host: %d passed, %d failed\n", passed, failed);
        return 1;
    }
    test_sys_spawn();
    test_sys_pipe();
    test_sys_input();
    test_hid();
    test_hub();
    test_usbstor();
    test_ventoy();
    test_sys_display();
    test_pcidev();
    printf("M8 host: %d passed, %d failed\n", passed, failed);
    return failed != 0;
}

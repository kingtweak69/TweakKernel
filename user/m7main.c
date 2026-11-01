#include "m7lib.h"

/* M7 ring-3 acceptance workload. Spawned by the kernel after M5_OK when an
 * NVMe data disk is attached. It reads files through NVMe -> GPT -> FAT,
 * then loads real PE32+ executables built by clang/lld-link from that disk
 * and runs them as processes. One ordered marker per area; the kernel
 * prints M7_OK only after this process exits 0 and every object is gone. */

#define GAMES "Games/Tweak Test/"

static const char k_readme[] =
    "TweakKernel M7 data volume. This file is read from NVMe through GPT and FAT32.\n";
#define BIG_SIZE (300ul * 1024 + 123)

static unsigned char g_buf[64 * 1024];

static long open0(const char *path) {
    return tweak_fs_open(0, path, m4_len(path), 0);
}

static void test_volumes(void) {
    CHECK(tweak_abi_info(0) == 2);
    CHECK(tweak_abi_info(1) >= 79); /* later milestones append calls */
    long feat = tweak_abi_info(2);
    CHECK((feat & TWEAK_FEATURE_STORAGE) && (feat & TWEAK_FEATURE_PE_IMAGE));
    TweakVolumeInfo v;
    CHECK(tweak_volume_info(0, &v, sizeof(v)) == 0 && v.size == sizeof(v) && v.fs_type == 32 &&
          m7_streq(v.label, "TWEAKGAMES") && v.partition == 1 && v.cluster_bytes == 512);
    CHECK(tweak_volume_info(1, &v, sizeof(v)) == 0 && v.fs_type == 16 && m7_streq(v.label, "TWEAKDATA2") &&
          v.partition == 2);
    /* 2 is the TweakFS root (M9); 3 is the boot stick's EFI partition, read
     * over USB mass storage (M16); there is no fifth. */
    CHECK(tweak_volume_info(3, &v, sizeof(v)) == 0 && v.fs_type == 16 && m7_streq(v.label, "TWEAKKERNEL") &&
          v.partition == 1);
    CHECK(tweak_volume_info(4, &v, sizeof(v)) == -TWEAK_ERR_NOENT);
    CHECK(tweak_volume_info(0, &v, 16) == -TWEAK_ERR_INVAL);
    CHECK(tweak_volume_info(0, (TweakVolumeInfo *)0x10, sizeof(v)) == -TWEAK_ERR_FAULT);
    say("m7: volumes\n");
}

static void test_files(void) {
    long f = open0(GAMES "Data/readme.txt");
    CHECK(f > 0);
    TweakFileInfo info;
    CHECK(tweak_file_query(f, &info) == 0 && info.size == sizeof(k_readme) - 1);
    char buf[128];
    CHECK(tweak_file_read(f, buf, sizeof(buf), 0) == (long)(sizeof(k_readme) - 1));
    CHECK(m7_memeq(buf, k_readme, sizeof(k_readme) - 1));
    CHECK(tweak_file_read(f, buf, 5, 10) == 5 && m7_memeq(buf, k_readme + 10, 5));
    CHECK(tweak_file_read(f, buf, 5, info.size) == 0);
    CHECK(tweak_file_write(f, buf, 1, 0) == -TWEAK_ERR_PERM); /* read-only handle */
    CHECK(tweak_file_read(f, (void *)0x10, 5, 0) == -TWEAK_ERR_FAULT);
    CHECK(tweak_close(f) == 0);

    /* Windows path semantics: either separator, any case, 8.3 aliases. */
    f = tweak_fs_open(0, "\\games\\TWEAK TEST\\data\\README.TXT", 33, 0);
    CHECK(f > 0 && tweak_file_read(f, buf, 6, 0) == 6 && m7_memeq(buf, "TweakK", 6));
    CHECK(tweak_close(f) == 0);
    f = open0("short.txt");
    CHECK(f > 0 && tweak_file_read(f, buf, sizeof(buf), 0) == 9 && m7_memeq(buf, "8.3 only\n", 9));
    CHECK(tweak_close(f) == 0);
    f = open0("GAMES/TWEAKT~1/DATA/README.TXT"); /* the generated short name */
    CHECK(f > 0 && tweak_close(f) == 0);
    f = open0(GAMES "Data/\xc3\x9cn\xc3\xaf" "c\xc3\xb8" "d\xc3\xa9 \xc3\xb1" "ame.txt"); /* UTF-8 LFN */
    CHECK(f > 0 && tweak_file_read(f, buf, sizeof(buf), 0) == 10 && m7_memeq(buf, "utf-8 lfn\n", 10));
    CHECK(tweak_close(f) == 0);

    CHECK(open0(GAMES "Data/missing.txt") == -TWEAK_ERR_NOENT);
    CHECK(open0("Nope/readme.txt") == -TWEAK_ERR_NOENT);
    CHECK(open0(GAMES "Data") == -TWEAK_ERR_INVAL);                 /* a directory */
    CHECK(open0(GAMES "Data/readme.txt/x") == -TWEAK_ERR_INVAL);    /* a file used as a directory */
    CHECK(tweak_fs_open(0, "", 0, 0) == -TWEAK_ERR_INVAL);
    CHECK(tweak_fs_open(0, "a\0b", 3, 0) == -TWEAK_ERR_INVAL);
    CHECK(tweak_fs_open(0, "readme.txt", 10, 0x10) == -TWEAK_ERR_INVAL); /* flags */
    CHECK(tweak_fs_open(0, "SHORT.TXT", 9, 1) == -TWEAK_ERR_PERM);      /* M9: write on read-only FAT */
    CHECK(tweak_fs_open(9, "readme.txt", 10, 0) == -TWEAK_ERR_NOENT); /* no volume 9 */
    CHECK(tweak_fs_open(0, (const char *)0x10, 10, 0) == -TWEAK_ERR_FAULT);

    f = tweak_fs_open(1, "HELLO.TXT", 9, 0);
    CHECK(f > 0 && tweak_file_read(f, buf, sizeof(buf), 0) == 17 && m7_memeq(buf, "hello from FAT16\n", 17));
    CHECK(tweak_close(f) == 0);
    say("m7: files\n");
}

static unsigned char big_at(unsigned long i) {
    return (unsigned char)((i * 7 + (i >> 9)) & 0xFF);
}

static void test_fragmented(void) {
    long f = open0(GAMES "Data/big.bin");
    CHECK(f > 0);
    TweakFileInfo info;
    CHECK(tweak_file_query(f, &info) == 0 && info.size == BIG_SIZE);
    /* Large sequential reads across many fragmented clusters. */
    unsigned long off = 0;
    while (off < BIG_SIZE) {
        long got = tweak_file_read(f, g_buf, sizeof(g_buf), off);
        CHECK(got > 0);
        for (long i = 0; i < got; i++) CHECK(g_buf[i] == big_at(off + (unsigned long)i));
        off += (unsigned long)got;
    }
    CHECK(off == BIG_SIZE && tweak_file_read(f, g_buf, 1, off) == 0);
    /* Odd-sized reads, then a backwards seek (the cursor must restart). */
    long got = tweak_file_read(f, g_buf, 777, 200001);
    CHECK(got == 777);
    for (long i = 0; i < got; i++) CHECK(g_buf[i] == big_at(200001 + (unsigned long)i));
    got = tweak_file_read(f, g_buf, 1000, 3);
    CHECK(got == 1000);
    for (long i = 0; i < got; i++) CHECK(g_buf[i] == big_at(3 + (unsigned long)i));
    CHECK(tweak_close(f) == 0);
    say("m7: fragmented read\n");
}

static void test_directories(void) {
    static const char *const want[] = {".", "..", "readme.txt", "big.bin", "filler.bin",
                                       "\xc3\x9cn\xc3\xaf" "c\xc3\xb8" "d\xc3\xa9 \xc3\xb1" "ame.txt"};
    TweakDirEntry e;
    const char *dir = GAMES "Data";
    unsigned long n = 0;
    for (;; n++) {
        long r = tweak_fs_readdir(0, dir, m4_len(dir), n, &e, sizeof(e));
        CHECK(r == 0 || r == 1);
        if (r == 0) break;
        CHECK(n < sizeof(want) / sizeof(want[0]) && m7_streq(e.name, want[n]) && e.size == sizeof(e));
        if (n == 3) CHECK(e.file_size == BIG_SIZE && !(e.attr & TWEAK_FATTR_DIRECTORY));
        if (n < 2) CHECK(e.attr & TWEAK_FATTR_DIRECTORY);
    }
    CHECK(n == sizeof(want) / sizeof(want[0])); /* the deleted entry is skipped */
    /* The FAT32 root: label skipped, Games first. */
    CHECK(tweak_fs_readdir(0, "", 0, 0, &e, sizeof(e)) == 1 && m7_streq(e.name, "Games") &&
          (e.attr & TWEAK_FATTR_DIRECTORY));
    CHECK(tweak_fs_readdir(0, "", 0, 1, &e, sizeof(e)) == 1 && m7_streq(e.name, "SHORT.TXT"));
    CHECK(tweak_fs_readdir(0, "", 0, 2, &e, sizeof(e)) == 0);
    const char *file = GAMES "Data/readme.txt";
    CHECK(tweak_fs_readdir(0, file, m4_len(file), 0, &e, sizeof(e)) == -TWEAK_ERR_INVAL);
    CHECK(tweak_fs_readdir(0, "Nope", 4, 0, &e, sizeof(e)) == -TWEAK_ERR_NOENT);
    CHECK(tweak_fs_readdir(0, "", 0, 0, &e, 16) == -TWEAK_ERR_INVAL);
    say("m7: directories\n");
}

/* Finds an exported symbol's RVA in a mapped image. */
static unsigned long export_rva(unsigned long base, const char *name) {
    const unsigned char *b = (const unsigned char *)base;
    const unsigned char *opt = b + *(const unsigned int *)(b + 0x3C) + 24;
    unsigned int dir = *(const unsigned int *)(opt + 112);
    if (!dir) return 0;
    const unsigned char *ed = b + dir;
    unsigned int names = *(const unsigned int *)(ed + 24);
    const unsigned int *funcs = (const unsigned int *)(b + *(const unsigned int *)(ed + 28));
    const unsigned int *namev = (const unsigned int *)(b + *(const unsigned int *)(ed + 32));
    const unsigned short *ords = (const unsigned short *)(b + *(const unsigned int *)(ed + 36));
    for (unsigned int i = 0; i < names; i++) {
        if (m7_streq((const char *)(b + namev[i]), name)) return funcs[ords[i]];
    }
    return 0;
}

static long load(const char *path) {
    long f = open0(path);
    CHECK(f > 0);
    long img = tweak_image_create(f);
    CHECK(tweak_close(f) == 0);
    return img;
}

static void test_rejected(void) {
    CHECK(load("Games/Legacy/old32.exe") == -TWEAK_ERR_NOTSUP); /* 32-bit PE32 */
    CHECK(load(GAMES "Data/readme.txt") == -TWEAK_ERR_INVAL);   /* not a PE */
    CHECK(tweak_image_create(0x1234) == -TWEAK_ERR_BADH);
    /* A plain section is not an image. */
    long s = tweak_section_create(4096, 0);
    CHECK(s > 0);
    TweakImageInfo ii;
    CHECK(tweak_image_query(s, &ii, sizeof(ii)) == -TWEAK_ERR_INVAL && tweak_image_map(s, 0, 0) == -TWEAK_ERR_INVAL);
    CHECK(tweak_close(s) == 0);
    say("m7: image rejected\n");
}

static void test_map(void) {
    long img = load(GAMES "Hello World.exe");
    CHECK(img > 0);
    TweakImageInfo ii;
    CHECK(tweak_image_query(img, &ii, sizeof(ii)) == 0 && ii.size == sizeof(ii));
    CHECK(ii.image_base == 0x140000000ul && ii.entry_rva == 0x1000 && ii.subsystem == 3);
    CHECK((ii.flags & TWEAK_IMAGE_RELOCATABLE) && !(ii.flags & TWEAK_IMAGE_IMPORTS) && !(ii.flags & TWEAK_IMAGE_DLL));
    /* First map lands on the preferred base, the second is relocated. */
    long a = tweak_image_map(img, 0, 0);
    long b = tweak_image_map(img, 0, 0);
    CHECK(a == 0x140000000l && b > 0 && b != a && (b & 0xFFFF) == 0);
    unsigned long rva = export_rva((unsigned long)a, "tweak_self");
    CHECK(rva != 0 && rva == export_rva((unsigned long)b, "tweak_self"));
    CHECK(*(const unsigned long *)((unsigned long)a + rva) == (unsigned long)a + rva);
    CHECK(*(const unsigned long *)((unsigned long)b + rva) == (unsigned long)b + rva); /* DIR64 applied */
    TweakVmInfo vi;
    CHECK(tweak_vm_query((unsigned long)a + 0x1000, &vi, sizeof(vi)) == 0 && vi.type == TWEAK_VM_TYPE_IMAGE &&
          vi.prot == RX && vi.region_base == (unsigned long)a && vi.region_size == ii.image_size);
    CHECK(tweak_vm_query((unsigned long)a, &vi, sizeof(vi)) == 0 && vi.prot == RO); /* headers */
    /* A loader-style IAT patch: RX -> RW -> RX on a private copy is allowed;
     * W+X never is. */
    CHECK(tweak_vm_protect((unsigned long)b + 0x1000, 4096, RW) == RX);
    CHECK(tweak_vm_protect((unsigned long)b + 0x1000, 4096, RX) == RW);
    CHECK(tweak_vm_protect((unsigned long)b + 0x1000, 4096, 7) == -TWEAK_ERR_INVAL);
    CHECK(tweak_vm_release((unsigned long)a) == -TWEAK_ERR_INVAL); /* images only unmap with IMAGE_UNMAP */
    CHECK(tweak_image_map(img, (unsigned long)a, 0) == -TWEAK_ERR_STATE); /* range in use */
    CHECK(tweak_image_map(img, 0x150001000ul, 0) == -TWEAK_ERR_INVAL); /* not 64 KiB aligned */
    CHECK(tweak_image_map(img, 0, 1) == -TWEAK_ERR_INVAL);
    CHECK(tweak_image_unmap((unsigned long)a + 0x1000) == -TWEAK_ERR_FAULT);
    CHECK(tweak_image_unmap((unsigned long)a) == 0 && tweak_image_unmap((unsigned long)b) == 0);
    CHECK(tweak_vm_query((unsigned long)a, &vi, sizeof(vi)) == 0 && vi.state == TWEAK_VM_STATE_FREE);
    CHECK(tweak_close(img) == 0);
    say("m7: image map and relocate\n");
}

static long run(long img, long ldr, const char *name) {
    long p = tweak_process_create_image(img, name, m4_len(name), ldr, 0);
    CHECK(p > 0);
    TweakExitInfo ei;
    CHECK(tweak_wait_one(p, TWEAK_WAIT_INFINITE) == 0);
    CHECK(tweak_exit_info(p, &ei, sizeof(ei)) == 0 && ei.reason == TWEAK_EXIT_NORMAL);
    CHECK(tweak_close(p) == 0);
    return ei.status;
}

static void test_exe(void) {
    long img = load(GAMES "Hello World.exe");
    CHECK(img > 0);
    CHECK(run(img, 0, "Hello World.ex") == 0x77);
    CHECK(run(img, 0, "hello-again") == 0x77); /* the image object is reusable */
    CHECK(tweak_process_create_image(img, "", 0, 0, 0) == -TWEAK_ERR_INVAL);
    CHECK(tweak_process_create_image(img, "x", 1, 0, 1) == -TWEAK_ERR_INVAL);
    CHECK(tweak_close(img) == 0);
    say("m7: windows exe ran\n");
}

static void test_imports(void) {
    long exe = load(GAMES "imports.exe");
    long ldr = load(GAMES "tkldr.dll");
    CHECK(exe > 0 && ldr > 0);
    TweakImageInfo ii;
    CHECK(tweak_image_query(exe, &ii, sizeof(ii)) == 0 && (ii.flags & TWEAK_IMAGE_IMPORTS));
    CHECK(tweak_image_query(ldr, &ii, sizeof(ii)) == 0 && (ii.flags & TWEAK_IMAGE_DLL));
    /* The kernel resolves no imports: without a loader the exe is refused. */
    CHECK(tweak_process_create_image(exe, "imports", 7, 0, 0) == -TWEAK_ERR_STATE);
    CHECK(tweak_process_create_image(ldr, "dll", 3, 0, 0) == -TWEAK_ERR_INVAL); /* a DLL is not a program */
    CHECK(run(exe, ldr, "imports.exe") == 0x78);
    CHECK(tweak_close(exe) == 0 && tweak_close(ldr) == 0);
    say("m7: imports via loader\n");
}

void main(void) {
    test_volumes();
    test_files();
    test_fragmented();
    test_directories();
    test_rejected();
    test_map();
    test_exe();
    test_imports();
    say("m7: done\n");
    tweak_exit(0);
}

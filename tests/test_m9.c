/* M9 host harness: the TweakFS syscalls through the production syscall
 * layer (FS_OPEN flags, FILE_WRITE/FILE_SET_SIZE, FS_MKDIR/REMOVE/RENAME/
 * STAT, VOLUME_INFO and FS_READDIR on TweakFS), with build/data.img as a
 * writable RAM block device, the M10 snapshot calls (FS_SNAPSHOT_*), plus
 * the RTC date arithmetic. The filesystem itself is covered by
 * tests/test_tfs.c (including crash injection). */
#include "kstubs.h"

#include "kernel/platform/pc/rtc.h"
#include "tweak/accept.h"
#include "tweak/arch.h"
#include "tweak/clock.h"
#include "tweak/heap.h"
#include "tweak/io.h"
#include "tweak/kproc.h"
#include "tweak/layout.h"
#include "tweak/pmm.h"
#include "tweak/process.h"
#include "tweak/string.h"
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

#define ROOT 2 /* the TweakFS volume on data.img */

/* rtc.c's port I/O, unused here (only rtc_to_epoch is tested). */
void arch_outb(u16 port, u8 v) { (void)port, (void)v; }
u8 arch_inb(u16 port) { (void)port; return 0; }
void arch_pause(void) {}

typedef struct {
    u8 *data;
    u64 size;
    long writes;
    int fail_writes;
} Ram;
static Ram g_ram;

static int ram_read(BlockDev *dev, u64 lba, u32 count, void *buf) {
    Ram *r = dev->priv;
    if (lba * 512 > r->size || (u64)count * 512 > r->size - lba * 512) return -1;
    memcpy(buf, r->data + lba * 512, (u64)count * 512);
    return 0;
}
static int ram_write(BlockDev *dev, u64 lba, u32 count, const void *buf) {
    Ram *r = dev->priv;
    if (r->fail_writes || lba * 512 > r->size || (u64)count * 512 > r->size - lba * 512) return -1;
    memcpy(r->data + lba * 512, buf, (u64)count * 512);
    r->writes += count;
    return 0;
}
static int ram_flush(BlockDev *dev) {
    (void)dev;
    return 0;
}
static BlockDev g_ramdev = {"ram0", 0, ram_read, ram_write, ram_flush, &g_ram};

static i64 sys6(u64 num, u64 a0, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5) {
    Thread *t = thread_current();
    if (!t || t->state != PROC_RUNNING) abort();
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

static Process *start(const char *name) {
    Process *p = proc_create(name, user_m4_child_elf, user_m4_child_elf_len, 1, -1);
    if (!p) abort();
    sched_start();
    return p;
}

static u8 *g_path;
static i64 call_path(u64 num, u64 vol, const char *path, u64 a3, u64 a4) {
    memcpy(g_path, path, strlen(path));
    return sys6(num, vol, (u64)(uptr)g_path, strlen(path), a3, a4, 0);
}
static i64 open_(u64 vol, const char *path, u64 flags) { return call_path(TWEAK_SYS_FS_OPEN, vol, path, flags, 0); }
static i64 mkdir_(const char *path) { return call_path(TWEAK_SYS_FS_MKDIR, ROOT, path, 0, 0); }
static i64 remove_(const char *path) { return call_path(TWEAK_SYS_FS_REMOVE, ROOT, path, 0, 0); }
static i64 rename_(const char *a, const char *b, u8 *ub2) {
    memcpy(g_path, a, strlen(a));
    memcpy(ub2, b, strlen(b));
    return sys6(TWEAK_SYS_FS_RENAME, ROOT, (u64)(uptr)g_path, strlen(a), (u64)(uptr)ub2, strlen(b), 0);
}

static void test_syscalls(void) {
    Process *p = start("m9-fs");
    g_path = ubuf(p, 4096);
    u8 *ub2 = ubuf(p, 4096);
    u8 *buf = ubuf(p, (1 << 20) + 4096);
    u8 *out = ubuf(p, 4096);

    /* VOLUME_INFO and READDIR on TweakFS. */
    CHECK(sys6(TWEAK_SYS_VOLUME_INFO, ROOT, (u64)(uptr)out, 64, 0, 0, 0) == 0);
    TweakVolumeInfo vi;
    memcpy(&vi, out, sizeof(vi));
    CHECK(vi.fs_type == TWEAK_FS_TWEAKFS && vi.flags == 0 && strcmp(vi.label, "TWEAKOS") == 0 &&
          vi.cluster_bytes == 4096 && vi.partition == 3 && vi.sectors == 64 * 2048);
    u64 n = 0;
    TweakDirEntry de;
    memcpy(g_path, "TweakOS/System", 14);
    while (sys6(TWEAK_SYS_FS_READDIR, ROOT, (u64)(uptr)g_path, 14, n, (u64)(uptr)out, sizeof(de)) == 1) n++;
    CHECK(n == 10); /* init tsh hello gpu net nc claude audio tkldr.dll version.txt */
    memcpy(&de, out, sizeof(de));
    memcpy(g_path, "TweakOS/System/init", 19);
    CHECK(sys6(TWEAK_SYS_FS_READDIR, ROOT, (u64)(uptr)g_path, 19, 0, (u64)(uptr)out, sizeof(de)) == -TWEAK_ERR_INVAL);

    /* FS_OPEN flag rules. */
    CHECK(open_(0, "SHORT.TXT", TWEAK_OPEN_WRITE) == -TWEAK_ERR_PERM);   /* FAT is read-only */
    CHECK(open_(ROOT, "Users/a.txt", TWEAK_OPEN_CREATE) == -TWEAK_ERR_INVAL); /* CREATE needs WRITE */
    CHECK(open_(ROOT, "Users/a.txt", TWEAK_OPEN_WRITE | TWEAK_OPEN_EXCLUSIVE) == -TWEAK_ERR_INVAL);
    CHECK(open_(ROOT, "Users/a.txt", 0x10) == -TWEAK_ERR_INVAL);
    CHECK(open_(ROOT, "Users/a.txt", 0) == -TWEAK_ERR_NOENT);
    i64 f = open_(ROOT, "Users/a.txt", TWEAK_OPEN_WRITE | TWEAK_OPEN_CREATE | TWEAK_OPEN_EXCLUSIVE);
    CHECK(f > 0 && (sys6(TWEAK_SYS_HANDLE_INFO, (u64)f, 0, 0, 0, 0, 0) & 0xFFFFFFFF) ==
                       (HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE | HANDLE_RIGHT_QUERY));
    CHECK(open_(ROOT, "Users/a.txt", TWEAK_OPEN_WRITE | TWEAK_OPEN_CREATE | TWEAK_OPEN_EXCLUSIVE) ==
          -TWEAK_ERR_EXIST);
    CHECK(open_(ROOT, "Users", 0) == -TWEAK_ERR_INVAL); /* a directory */

    /* Writes, reads, sizes. */
    for (u32 i = 0; i < (1 << 20); i++) buf[i] = (u8)(i * 31 + 7);
    CHECK(sys6(TWEAK_SYS_FILE_WRITE, (u64)f, (u64)(uptr)buf, 1 << 20, 100, 0, 0) == 1 << 20);
    CHECK(sys6(TWEAK_SYS_FILE_WRITE, (u64)f, (u64)(uptr)buf, (1 << 20) + 1, 0, 0, 0) == -TWEAK_ERR_INVAL);
    CHECK(sys6(TWEAK_SYS_FILE_WRITE, (u64)f, TWEAK_KERNEL_VMA, 10, 0, 0, 0) == -TWEAK_ERR_FAULT);
    CHECK(sys6(TWEAK_SYS_FILE_QUERY, (u64)f, (u64)(uptr)out, 0, 0, 0, 0) == 0);
    TweakFileInfo fi;
    memcpy(&fi, out, sizeof(fi));
    CHECK(fi.size == (1 << 20) + 100);
    CHECK(sys6(TWEAK_SYS_FILE_READ, (u64)f, (u64)(uptr)out, 200, 0, 0, 0) == 200 && out[0] == 0 && out[99] == 0 &&
          out[100] == buf[0] && out[199] == buf[99]);
    CHECK(sys6(TWEAK_SYS_FILE_SET_SIZE, (u64)f, 50, 0, 0, 0, 0) == 0);
    CHECK(sys6(TWEAK_SYS_FILE_QUERY, (u64)f, (u64)(uptr)out, 0, 0, 0, 0) == 0);
    memcpy(&fi, out, sizeof(fi));
    CHECK(fi.size == 50);
    CHECK(sys6(TWEAK_SYS_FILE_SET_SIZE, (u64)f, 1ULL << 41, 0, 0, 0, 0) == -TWEAK_ERR_INVAL);
    /* A second handle sees the first one's writes and sizes. */
    i64 r = open_(ROOT, "users/A.TXT", 0);
    CHECK(r > 0 && sys6(TWEAK_SYS_FILE_WRITE, (u64)r, (u64)(uptr)buf, 1, 0, 0, 0) == -TWEAK_ERR_PERM);
    CHECK(sys6(TWEAK_SYS_FILE_SET_SIZE, (u64)r, 0, 0, 0, 0, 0) == -TWEAK_ERR_PERM);
    memcpy(ub2, "xyz", 3);
    CHECK(sys6(TWEAK_SYS_FILE_WRITE, (u64)f, (u64)(uptr)ub2, 3, 50, 0, 0) == 3);
    CHECK(sys6(TWEAK_SYS_FILE_READ, (u64)r, (u64)(uptr)out, 100, 0, 0, 0) == 53 && memcmp(out + 50, "xyz", 3) == 0);

    /* STAT. */
    CHECK(call_path(TWEAK_SYS_FS_STAT, ROOT, "Users/a.txt", (u64)(uptr)out, 32) == 0);
    TweakStat st;
    memcpy(&st, out, sizeof(st));
    CHECK(st.size == 32 && st.type == 1 && st.bytes == 53 && st.mtime == 0 && st.id > 1);
    CHECK(call_path(TWEAK_SYS_FS_STAT, ROOT, "", (u64)(uptr)out, 32) == 0);
    memcpy(&st, out, sizeof(st));
    CHECK(st.type == 2 && st.id == 1);
    CHECK(call_path(TWEAK_SYS_FS_STAT, 0, "SHORT.TXT", (u64)(uptr)out, 32) == 0);
    memcpy(&st, out, sizeof(st));
    CHECK(st.type == 1 && st.bytes == 9);
    CHECK(call_path(TWEAK_SYS_FS_STAT, ROOT, "nope", (u64)(uptr)out, 32) == -TWEAK_ERR_NOENT);
    CHECK(call_path(TWEAK_SYS_FS_STAT, ROOT, "Users/a.txt", (u64)(uptr)out, 16) == -TWEAK_ERR_INVAL);
    CHECK(call_path(TWEAK_SYS_FS_STAT, 9, "x", (u64)(uptr)out, 32) == -TWEAK_ERR_NOENT);

    /* Open files cannot be removed or replaced. */
    CHECK(remove_("Users/a.txt") == -TWEAK_ERR_STATE);
    CHECK(mkdir_("Users/d") == 0 && mkdir_("Users/d") == -TWEAK_ERR_EXIST);
    i64 g = open_(ROOT, "Users/d/b.txt", TWEAK_OPEN_WRITE | TWEAK_OPEN_CREATE);
    CHECK(g > 0 && sys6(TWEAK_SYS_CLOSE, (u64)g, 0, 0, 0, 0, 0) == 0);
    CHECK(rename_("Users/d/b.txt", "Users/a.txt", ub2) == -TWEAK_ERR_STATE);
    CHECK(sys6(TWEAK_SYS_CLOSE, (u64)f, 0, 0, 0, 0, 0) == 0);
    CHECK(rename_("Users/d/b.txt", "Users/a.txt", ub2) == -TWEAK_ERR_STATE); /* r still open */
    CHECK(sys6(TWEAK_SYS_CLOSE, (u64)r, 0, 0, 0, 0, 0) == 0);
    CHECK(rename_("Users/d/b.txt", "Users/a.txt", ub2) == 0);
    CHECK(remove_("Users") == -TWEAK_ERR_NOTEMPTY);
    CHECK(remove_("Users/d") == 0 && remove_("Users/d") == -TWEAK_ERR_NOENT);
    /* ':' is an ordinary name character (only '/' and '\\' are reserved). */
    CHECK(rename_("Users/a.txt", "Users/c:x", ub2) == 0 && rename_("Users/c:x", "Users/a.txt", ub2) == 0);
    CHECK(mkdir_("Users/bad\x01") == -TWEAK_ERR_INVAL && mkdir_("") == -TWEAK_ERR_INVAL);
    CHECK(call_path(TWEAK_SYS_FS_MKDIR, 0, "x", 0, 0) == -TWEAK_ERR_PERM); /* FAT */
    CHECK(call_path(TWEAK_SYS_FS_MKDIR, 7, "x", 0, 0) == -TWEAK_ERR_NOENT);
    CHECK(call_path(TWEAK_SYS_FS_REMOVE, 0, "SHORT.TXT", 0, 0) == -TWEAK_ERR_PERM);
    /* TRUNCATE on open. */
    i64 t = open_(ROOT, "Users/a.txt", TWEAK_OPEN_WRITE | TWEAK_OPEN_TRUNCATE);
    CHECK(t > 0 && sys6(TWEAK_SYS_FILE_QUERY, (u64)t, (u64)(uptr)out, 0, 0, 0, 0) == 0);
    memcpy(&fi, out, sizeof(fi));
    CHECK(fi.size == 0 && sys6(TWEAK_SYS_CLOSE, (u64)t, 0, 0, 0, 0, 0) == 0);
    CHECK(remove_("Users/a.txt") == 0);

    /* A full volume reports NOSPC and stays consistent. */
    i64 big = open_(ROOT, "fill", TWEAK_OPEN_WRITE | TWEAK_OPEN_CREATE);
    u64 off = 0;
    i64 w = 0;
    while ((w = sys6(TWEAK_SYS_FILE_WRITE, (u64)big, (u64)(uptr)buf, 1 << 20, off, 0, 0)) > 0) off += 1 << 20;
    CHECK(w == -TWEAK_ERR_NOSPC && off > (40ULL << 20));
    CHECK(sys6(TWEAK_SYS_CLOSE, (u64)big, 0, 0, 0, 0, 0) == 0 && remove_("fill") == 0);
    Volume *v = volume_get(ROOT);
    TfsCheck c;
    CHECK(tfs_fsck(v->tfs, &c) == 0);

    /* RAM files resize within their capacity. */
    i64 rf = sys6(TWEAK_SYS_FILE_CREATE, 10, 100, 0, 0, 0, 0);
    CHECK(sys6(TWEAK_SYS_FILE_SET_SIZE, (u64)rf, 100, 0, 0, 0, 0) == 0);
    CHECK(sys6(TWEAK_SYS_FILE_SET_SIZE, (u64)rf, 101, 0, 0, 0, 0) == -TWEAK_ERR_NOMEM);
    CHECK(sys6(TWEAK_SYS_CLOSE, (u64)rf, 0, 0, 0, 0, 0) == 0);

    /* M10: snapshots. */
    i64 sid = call_path(TWEAK_SYS_FS_SNAPSHOT_CREATE, ROOT, "before", 0, 0);
    CHECK(sid > 0);
    CHECK(call_path(TWEAK_SYS_FS_SNAPSHOT_CREATE, ROOT, "BEFORE", 0, 0) == -TWEAK_ERR_EXIST);
    CHECK(call_path(TWEAK_SYS_FS_SNAPSHOT_CREATE, ROOT, "a/b", 0, 0) == -TWEAK_ERR_INVAL);
    CHECK(call_path(TWEAK_SYS_FS_SNAPSHOT_CREATE, ROOT, "0123456789012345678901234567890123456789012345678901234567890123",
                    0, 0) == -TWEAK_ERR_INVAL); /* 64 bytes */
    CHECK(call_path(TWEAK_SYS_FS_SNAPSHOT_CREATE, 0, "x", 0, 0) == -TWEAK_ERR_PERM); /* FAT */
    CHECK(sys6(TWEAK_SYS_FS_SNAPSHOT_CREATE, ROOT, (u64)(uptr)g_path, 0, 0, 0, 0) == -TWEAK_ERR_INVAL);
    CHECK(sys6(TWEAK_SYS_FS_SNAPSHOT_LIST, ROOT, 0, (u64)(uptr)out, sizeof(TweakSnapshot), 0, 0) == 1);
    TweakSnapshot ts;
    memcpy(&ts, out, sizeof(ts));
    CHECK(ts.size == sizeof(ts) && (i64)ts.id == sid && !strcmp(ts.name, "before") && ts.flags == 0 &&
          ts.generation == v->tfs->sb.generation && ts.blocks > 10);
    CHECK(sys6(TWEAK_SYS_FS_SNAPSHOT_LIST, ROOT, 1, (u64)(uptr)out, sizeof(TweakSnapshot), 0, 0) == 0);
    CHECK(sys6(TWEAK_SYS_FS_SNAPSHOT_LIST, ROOT, 0, (u64)(uptr)out, 100, 0, 0) == -TWEAK_ERR_INVAL);
    CHECK(sys6(TWEAK_SYS_FS_SNAPSHOT_LIST, ROOT, 0, TWEAK_KERNEL_VMA, sizeof(TweakSnapshot), 0, 0) == -TWEAK_ERR_FAULT);
    CHECK(sys6(TWEAK_SYS_FS_SNAPSHOT_LIST, 0, 0, (u64)(uptr)out, sizeof(TweakSnapshot), 0, 0) == 0); /* FAT: none */
    CHECK(sys6(TWEAK_SYS_FS_SNAPSHOT_LIST, 9, 0, (u64)(uptr)out, sizeof(TweakSnapshot), 0, 0) == -TWEAK_ERR_NOENT);
    /* Change the volume, then roll back: refused while a file is open. */
    i64 h = open_(ROOT, "Users/after.txt", TWEAK_OPEN_WRITE | TWEAK_OPEN_CREATE);
    CHECK(h > 0 && sys6(TWEAK_SYS_FILE_WRITE, (u64)h, (u64)(uptr)buf, 10, 0, 0, 0) == 10);
    CHECK(sys6(TWEAK_SYS_FS_SNAPSHOT_ROLLBACK, ROOT, (u64)sid, 0, 0, 0, 0) == -TWEAK_ERR_STATE);
    CHECK(sys6(TWEAK_SYS_CLOSE, (u64)h, 0, 0, 0, 0, 0) == 0);
    CHECK(sys6(TWEAK_SYS_FS_SNAPSHOT_ROLLBACK, ROOT, (u64)sid, 4, 0, 0, 0) == -TWEAK_ERR_INVAL);
    CHECK(sys6(TWEAK_SYS_FS_SNAPSHOT_ROLLBACK, ROOT, 999, 0, 0, 0, 0) == -TWEAK_ERR_NOENT);
    CHECK(sys6(TWEAK_SYS_FS_SNAPSHOT_ROLLBACK, ROOT, 0, 0, 0, 0, 0) == -TWEAK_ERR_NOENT);
    CHECK(sys6(TWEAK_SYS_FS_SNAPSHOT_ROLLBACK, 0, (u64)sid, 0, 0, 0, 0) == -TWEAK_ERR_PERM);
    CHECK(sys6(TWEAK_SYS_FS_SNAPSHOT_ROLLBACK, ROOT, (u64)sid, 0, 0, 0, 0) == 0);
    CHECK(call_path(TWEAK_SYS_FS_STAT, ROOT, "Users/after.txt", (u64)(uptr)out, 32) == -TWEAK_ERR_NOENT);
    /* At the next boot; scheduled snapshots cannot be deleted. */
    CHECK(sys6(TWEAK_SYS_FS_SNAPSHOT_ROLLBACK, ROOT, (u64)sid, TWEAK_ROLLBACK_AT_BOOT, 0, 0, 0) == 0);
    CHECK(sys6(TWEAK_SYS_FS_SNAPSHOT_LIST, ROOT, 0, (u64)(uptr)out, sizeof(TweakSnapshot), 0, 0) == 1);
    memcpy(&ts, out, sizeof(ts));
    CHECK(ts.flags == TWEAK_SNAPSHOT_SCHEDULED);
    CHECK(sys6(TWEAK_SYS_FS_SNAPSHOT_DELETE, ROOT, (u64)sid, 0, 0, 0, 0) == -TWEAK_ERR_STATE);
    CHECK(sys6(TWEAK_SYS_FS_SNAPSHOT_ROLLBACK, ROOT, 999, TWEAK_ROLLBACK_AT_BOOT, 0, 0, 0) == -TWEAK_ERR_NOENT);
    CHECK(sys6(TWEAK_SYS_FS_SNAPSHOT_ROLLBACK, ROOT, 0, TWEAK_ROLLBACK_AT_BOOT, 0, 0, 0) == 0); /* cancel */
    /* M11: trials. */
    CHECK(sys6(TWEAK_SYS_FS_BOOT_CONFIRM, ROOT, 0, 0, 0, 0, 0) == 0);
    CHECK(sys6(TWEAK_SYS_FS_SNAPSHOT_ROLLBACK, ROOT, (u64)sid, TWEAK_ROLLBACK_TRIAL, 0, 0, 0) == -TWEAK_ERR_INVAL);
    CHECK(sys6(TWEAK_SYS_FS_SNAPSHOT_ROLLBACK, ROOT, (u64)sid, TWEAK_ROLLBACK_TRIAL, 9, 0, 0) == -TWEAK_ERR_INVAL);
    CHECK(sys6(TWEAK_SYS_FS_SNAPSHOT_ROLLBACK, ROOT, (u64)sid, 3, 1, 0, 0) == -TWEAK_ERR_INVAL);
    CHECK(sys6(TWEAK_SYS_FS_SNAPSHOT_ROLLBACK, ROOT, 999, TWEAK_ROLLBACK_TRIAL, 1, 0, 0) == -TWEAK_ERR_NOENT);
    CHECK(sys6(TWEAK_SYS_FS_SNAPSHOT_ROLLBACK, ROOT, (u64)sid, TWEAK_ROLLBACK_TRIAL, 2, 0, 0) == 0);
    CHECK(sys6(TWEAK_SYS_FS_SNAPSHOT_LIST, ROOT, 0, (u64)(uptr)out, sizeof(TweakSnapshot), 0, 0) == 1);
    memcpy(&ts, out, sizeof(ts));
    CHECK(ts.flags == (TWEAK_SNAPSHOT_TRIAL | (2u << 8)));
    CHECK(sys6(TWEAK_SYS_FS_SNAPSHOT_DELETE, ROOT, (u64)sid, 0, 0, 0, 0) == -TWEAK_ERR_STATE);
    CHECK(sys6(TWEAK_SYS_FS_BOOT_CONFIRM, ROOT, 0, 0, 0, 0, 0) == 1);
    CHECK(sys6(TWEAK_SYS_FS_BOOT_CONFIRM, ROOT, 0, 0, 0, 0, 0) == 0);
    CHECK(sys6(TWEAK_SYS_FS_BOOT_CONFIRM, 0, 0, 0, 0, 0, 0) == 0);  /* FAT: never a trial */
    CHECK(sys6(TWEAK_SYS_FS_BOOT_CONFIRM, 9, 0, 0, 0, 0, 0) == -TWEAK_ERR_NOENT);
    CHECK(sys6(TWEAK_SYS_FS_SNAPSHOT_ROLLBACK, ROOT, (u64)sid, TWEAK_ROLLBACK_TRIAL, 1, 0, 0) == 0);
    CHECK(sys6(TWEAK_SYS_FS_SNAPSHOT_ROLLBACK, ROOT, 0, TWEAK_ROLLBACK_TRIAL, 0, 0, 0) == 0); /* ended */
    CHECK(v->tfs->sb.trial_snap == 0);
    CHECK(sys6(TWEAK_SYS_FS_SNAPSHOT_DELETE, ROOT, (u64)sid, 0, 0, 0, 0) == 0);
    CHECK(sys6(TWEAK_SYS_FS_SNAPSHOT_DELETE, ROOT, (u64)sid, 0, 0, 0, 0) == -TWEAK_ERR_NOENT);
    CHECK(sys6(TWEAK_SYS_FS_SNAPSHOT_DELETE, ROOT, 0, 0, 0, 0, 0) == -TWEAK_ERR_NOENT);
    CHECK(sys6(TWEAK_SYS_FS_SNAPSHOT_DELETE, 0, 1, 0, 0, 0, 0) == -TWEAK_ERR_PERM);
    CHECK(tfs_fsck(v->tfs, &c) == 0 && c.snapshots == 0);

    /* M15: the wall clock, from the boot RTC reading plus elapsed ticks. */
    clock_set_boot(0);
    CHECK(sys6(TWEAK_SYS_CLOCK_WALL, 0, 0, 0, 0, 0, 0) == -TWEAK_ERR_STATE);
    clock_set_boot(1761436800ULL);
    CHECK(sys6(TWEAK_SYS_CLOCK_WALL, 0, 0, 0, 0, 0, 0) == (i64)(1761436800ULL * 1000000000ULL));
    sim_ticks += 250;
    CHECK(sys6(TWEAK_SYS_CLOCK_WALL, 0, 0, 0, 0, 0, 0) == (i64)(1761436800ULL * 1000000000ULL + 2500000000ULL));
    CHECK(clock_now() == 1761436802ULL);
    /* 0.20.0 CLOCK_ADJUST: a local-time hardware clock moved to UTC. */
    CHECK(sys6(TWEAK_SYS_CLOCK_ADJUST, 18000, 0, 0, 0, 0, 0) == (i64)(1761436802ULL + 18000));
    CHECK(sys6(TWEAK_SYS_CLOCK_WALL, 0, 0, 0, 0, 0, 0) == (i64)((1761436800ULL + 18000) * 1000000000ULL + 2500000000ULL));
    CHECK(sys6(TWEAK_SYS_CLOCK_ADJUST, (u64)-18000, 0, 0, 0, 0, 0) == (i64)1761436802ULL);
    CHECK(sys6(TWEAK_SYS_CLOCK_ADJUST, 86401, 0, 0, 0, 0, 0) == -TWEAK_ERR_INVAL);
    CHECK(sys6(TWEAK_SYS_CLOCK_ADJUST, (u64)-86401, 0, 0, 0, 0, 0) == -TWEAK_ERR_INVAL);
    clock_set_boot(0);
    CHECK(sys6(TWEAK_SYS_CLOCK_ADJUST, 60, 0, 0, 0, 0, 0) == -TWEAK_ERR_STATE);
    clock_set_boot(1761436800ULL);
    CHECK(sys6(TWEAK_SYS_ABI_INFO, 1, 0, 0, 0, 0, 0) == 115);
    CHECK(sys6(TWEAK_SYS_CLOCK_NS, 0, 0, 0, 0, 0, 0) == sys6(TWEAK_SYS_TICKS, 0, 0, 0, 0, 0, 0) * 10000000);
    /* INPUT_INFO: the input drivers' counters (none in the simulation). */
    TweakInputInfo ii;
    CHECK(sys6(TWEAK_SYS_INPUT_INFO, (u64)(uptr)out, sizeof(ii), 0, 0, 0, 0) == 0);
    memcpy(&ii, out, sizeof(ii));
    CHECK(ii.size == 32 && ii.version == 1 && ii.ps2_present == 0);
    CHECK(sys6(TWEAK_SYS_INPUT_INFO, (u64)(uptr)out, 31, 0, 0, 0, 0) == -TWEAK_ERR_INVAL);
    CHECK((u64)sys6(TWEAK_SYS_ABI_INFO, 2, 0, 0, 0, 0, 0) & TWEAK_FEATURE_INPUT_INFO);
    CHECK(sys6(TWEAK_SYS_ABI_INFO, 2, 0, 0, 0, 0, 0) & TWEAK_FEATURE_WALL_CLOCK);
    /* KLOG_READ (0.17.0): the newest bytes of the log (kstubs' ring holds
     * "kstubs: log\n"), a zero capacity, and a buffer that isn't mapped. */
    CHECK(sys6(TWEAK_SYS_KLOG_READ, (u64)(uptr)out, 5, 0, 0, 0, 0) == 5 && memcmp(out, " log\n", 5) == 0);
    CHECK(sys6(TWEAK_SYS_KLOG_READ, (u64)(uptr)out, 4096, 0, 0, 0, 0) == 12 && memcmp(out, "kstubs: log\n", 12) == 0);
    CHECK(sys6(TWEAK_SYS_KLOG_READ, (u64)(uptr)out, 0, 0, 0, 0, 0) == -TWEAK_ERR_INVAL);
    CHECK(sys6(TWEAK_SYS_KLOG_READ, 0x10, 8, 0, 0, 0, 0) == -TWEAK_ERR_FAULT);

    /* A failing device: the volume goes read-only. 0.21: writes are batched,
     * so the device first sees this one when the batch is committed. */
    g_ram.fail_writes = 1;
    CHECK(mkdir_("Users/x") == 0);
    volume_sync_all();
    CHECK(mkdir_("Users/y") == -TWEAK_ERR_PERM && !volume_writable(v));
    g_ram.fail_writes = 0;
    CHECK(file_live_count() == 0);
    process_kill(p, 0, TWEAK_EXIT_KILLED, 0);
    while (g_nubufs) free(g_ubufs[--g_nubufs]);
    CHECK(proc_records_live() == 0 && sim_live == g_baseline_frames);
}

static void test_rtc(void) {
    CHECK(rtc_to_epoch(1970, 1, 1, 0, 0, 0) == 0);
    CHECK(rtc_to_epoch(2000, 3, 1, 0, 0, 0) == 951868800ULL);
    CHECK(rtc_to_epoch(2025, 10, 26, 0, 0, 0) == 1761436800ULL);
    CHECK(rtc_to_epoch(2024, 2, 29, 23, 59, 59) == 1709251199ULL); /* leap day */
    CHECK(rtc_to_epoch(2100, 3, 1, 12, 0, 0) == 4107585600ULL);   /* 2100 is not a leap year */
}

static void watchdog(int sig) {
    (void)sig;
    static const char msg[] = "FAIL: M9 host harness watchdog (hang)\n";
    (void)!write(1, msg, sizeof(msg) - 1);
    _exit(2);
}

int main(int argc, char **argv) {
    if (argc != 2) {
        printf("usage: %s data.img\n", argv[0]);
        return 2;
    }
    signal(SIGALRM, watchdog);
    alarm(300);
    FILE *fp = fopen(argv[1], "rb");
    if (!fp) return 2;
    fseek(fp, 0, SEEK_END);
    g_ram.size = (u64)ftell(fp);
    fseek(fp, 0, SEEK_SET);
    g_ram.data = malloc(g_ram.size);
    if (fread(g_ram.data, 1, g_ram.size, fp) != g_ram.size) return 2;
    fclose(fp);
    test_rtc();
    static u8 arena[48 << 20] __attribute__((aligned(16)));
    heap_init(arena, sizeof(arena), sizeof(arena), 0);
    u64 kernel = pmm_alloc();
    memset(arch_page_pointer(kernel, 0), 0, 4096);
    arch_paging_init(kernel);
    arch_paging_use_hhdm();
    g_ramdev.sectors = g_ram.size / 512;
    CHECK(blk_register(&g_ramdev) == 0 && volume_scan(&g_ramdev, 0) == 3 && volume_writable(volume_get(ROOT)));
    g_baseline_frames = sim_live;
    jmp_buf halt;
    sim_halt_jmp = &halt;
    if (setjmp(halt)) {
        printf("FAIL: kernel halted unexpectedly\n");
        return 1;
    }
    test_syscalls();
    printf("M9 host: %d passed, %d failed\n", passed, failed);
    return failed != 0;
}

/* TweakFS host tests: kernel/core/tfs.c on a RAM disk.
 *
 * Snapshots (v2) are checked the same way: a model of each snapshot's tree
 * is kept, rollbacks must reproduce it exactly, space comes back when the
 * last reference goes, and every snapshot operation goes through the
 * power-cut test too.
 *
 * Every operation is checked against a model and followed by a full fsck.
 * The crash test cuts the power after every possible sector write of an
 * operation (including inside the superblock write), remounts, and requires
 * the volume to be consistent and equal to either the state before or the
 * state after the operation. The image comes from scripts/tweakfs.py (the
 * independent implementation), and the result is written back so the build
 * can check it with the same tool. */
#include "tweak/heap.h"
#include "tweak/string.h"
#include "tweak/tfs.h"

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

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

typedef struct {
    u8 *img;
    u64 bytes;
    long budget;   /* sector writes left; -1 = unlimited */
    long writes;   /* sectors written */
    int flushes;
    int fail_reads;
} Disk;

static int d_read(void *ctx, u64 lba, u32 n, void *buf) {
    Disk *d = ctx;
    if (d->fail_reads || lba * 512 + (u64)n * 512 > d->bytes) return -1;
    memcpy(buf, d->img + lba * 512, (u64)n * 512);
    return 0;
}

static int d_write(void *ctx, u64 lba, u32 n, const void *buf) {
    Disk *d = ctx;
    if (lba * 512 + (u64)n * 512 > d->bytes) return -1;
    for (u32 i = 0; i < n; i++) {
        if (d->budget == 0) return -1; /* power is gone: nothing more lands */
        memcpy(d->img + (lba + i) * 512, (const u8 *)buf + i * 512, 512);
        d->writes++;
        if (d->budget > 0) d->budget--;
    }
    return 0;
}

static int d_flush(void *ctx) {
    Disk *d = ctx;
    d->flushes++;
    return d->budget == 0 ? -1 : 0;
}

static u64 fixed_now(void) { return 1761436800ULL; /* 2025-10-26 */ }

static TfsDev dev_of(Disk *d) {
    TfsDev dev = {d, d_read, d_write, d_flush, fixed_now};
    return dev;
}

static Disk g_disk;
static TfsVol g_v;

static int fsck_ok(TfsVol *v, const char *where) {
    TfsCheck c;
    int rc = tfs_fsck(v, &c);
    if (rc) printf("  fsck after %s: %s\n", where, c.why ? c.why : "?");
    return rc == 0;
}

static int slen(const char *s) { return (int)strlen(s); }

static i64 cat(TfsVol *v, const char *path, u8 *buf, u64 cap) {
    TfsStat st;
    int rc = tfs_lookup(v, path, (u64)slen(path), &st);
    if (rc) return rc;
    return tfs_read(v, st.ino, 0, buf, cap);
}

static int put(TfsVol *v, const char *path, const void *data, u64 len) {
    TfsStat st;
    int rc = tfs_create(v, path, (u64)slen(path), TFS_FILE, 0, &st);
    if (rc) return rc;
    if (st.size > len) {
        rc = tfs_truncate(v, st.ino, len);
        if (rc) return rc;
    }
    i64 w = tfs_write(v, st.ino, 0, data, len);
    return w < 0 ? (int)w : 0;
}

static u8 pat(u64 i, u32 seed) { return (u8)((i * 2654435761u + seed) >> 13); }

static void test_basic(void) {
    TfsVol *v = &g_v;
    TfsStat st;
    u8 *buf = malloc(4 << 20);
    CHECK(fsck_ok(v, "mount"));
    CHECK(tfs_lookup(v, "", 0, &st) == 0 && st.ino == TFS_ROOT_INO && st.type == TFS_DIR);
    CHECK(cat(v, "TweakOS/System/hello.txt", buf, 100) == 6 && memcmp(buf, "hello\n", 6) == 0);
    CHECK(cat(v, "/tweakos/SYSTEM/HELLO.TXT", buf, 100) == 6); /* case-insensitive */

    /* Create, write, read back, extend, overwrite the middle. */
    CHECK(tfs_create(v, "Home", 4, TFS_DIR, 1, &st) == 0 && st.type == TFS_DIR);
    CHECK(tfs_create(v, "Home", 4, TFS_DIR, 1, &st) == TFS_E_EXIST);
    CHECK(tfs_create(v, "Users", 5, TFS_DIR, 1, &st) == TFS_E_EXIST); /* made by mkfs */
    CHECK(tfs_create(v, "users", 5, TFS_DIR, 0, &st) == 0); /* existing, non-exclusive */
    CHECK(tfs_create(v, "Users/a.txt", 11, TFS_FILE, 1, &st) == 0 && st.size == 0);
    u32 a = st.ino;
    CHECK(tfs_write(v, a, 0, "abc", 3) == 3);
    CHECK(tfs_read(v, a, 0, buf, 10) == 3 && memcmp(buf, "abc", 3) == 0);
    CHECK(tfs_write(v, a, 10000, "Z", 1) == 1); /* a hole */
    CHECK(tfs_stat(v, a, &st) == 0 && st.size == 10001);
    CHECK(tfs_read(v, a, 0, buf, 20000) == 10001 && buf[5000] == 0 && buf[10000] == 'Z' && buf[2] == 'c');
    CHECK(tfs_write(v, a, 1, "XY", 2) == 2 && tfs_read(v, a, 0, buf, 4) == 4 && memcmp(buf, "aXY", 3) == 0);
    CHECK(fsck_ok(v, "small writes"));

    /* A file through the indirect and double-indirect ranges (> 2 MiB). */
    u64 big = (12 + 512 + 40) * 4096ULL + 777;
    for (u64 i = 0; i < big; i++) buf[i] = pat(i, 7);
    CHECK(tfs_create(v, "Users/big.bin", 13, TFS_FILE, 1, &st) == 0);
    u32 b = st.ino;
    for (u64 off = 0; off < big; off += 1 << 20) {
        u64 n = big - off < (1 << 20) ? big - off : (1 << 20);
        CHECK(tfs_write(v, b, off, buf + off, n) == (i64)n);
    }
    memset(buf, 0, big);
    CHECK(tfs_read(v, b, 0, buf, big) == (i64)big);
    int same = 1;
    for (u64 i = 0; i < big; i++) same &= buf[i] == pat(i, 7);
    CHECK(same);
    CHECK(fsck_ok(v, "big file"));
    /* Shrink into the indirect range, then extend: the tail reads zero. */
    CHECK(tfs_truncate(v, b, 13 * 4096 + 5) == 0);
    CHECK(tfs_stat(v, b, &st) == 0 && st.size == 13 * 4096 + 5);
    CHECK(tfs_truncate(v, b, 20 * 4096) == 0);
    CHECK(tfs_read(v, b, 13 * 4096, buf, 4096) == 4096 && buf[4] == pat(13 * 4096 + 4, 7) && buf[5] == 0 &&
          buf[4095] == 0);
    CHECK(fsck_ok(v, "truncate"));
    TfsCheck c1;
    CHECK(tfs_fsck(v, &c1) == 0);
    CHECK(tfs_truncate(v, b, 0) == 0);
    TfsCheck c2;
    CHECK(tfs_fsck(v, &c2) == 0 && c2.used_blocks < c1.used_blocks);

    /* Errors. */
    CHECK(tfs_create(v, "Users/a.txt/x", 13, TFS_FILE, 0, &st) == TFS_E_NOTDIR);
    CHECK(tfs_create(v, "nope/x", 6, TFS_FILE, 0, &st) == TFS_E_NOENT);
    CHECK(tfs_create(v, "Users/../x", 10, TFS_FILE, 0, &st) == TFS_E_PATH);
    CHECK(tfs_create(v, "Users/bad\x01", 10, TFS_FILE, 0, &st) == TFS_E_PATH);
    CHECK(tfs_create(v, "Users", 5, TFS_FILE, 0, &st) == TFS_E_ISDIR);
    CHECK(tfs_create(v, "Users/a.txt", 11, TFS_DIR, 0, &st) == TFS_E_EXIST);
    CHECK(tfs_create(v, "", 0, TFS_DIR, 0, &st) == TFS_E_EXIST);
    char longn[300];
    memset(longn, 'n', sizeof(longn));
    CHECK(tfs_create(v, longn, 256, TFS_FILE, 0, &st) == TFS_E_PATH);
    CHECK(tfs_create(v, longn, 255, TFS_FILE, 0, &st) == 0); /* the maximum */
    CHECK(tfs_remove(v, longn, 255, 0, 0) == 0);
    CHECK(tfs_write(v, TFS_ROOT_INO, 0, "x", 1) == TFS_E_ISDIR);
    CHECK(tfs_read(v, TFS_ROOT_INO, 0, buf, 1) == TFS_E_ISDIR);
    CHECK(tfs_remove(v, "Users", 5, 0, 0) == TFS_E_NOTEMPTY);
    CHECK(tfs_remove(v, "", 0, 0, 0) == TFS_E_BUSY);
    CHECK(tfs_remove(v, "Users/none", 10, 0, 0) == TFS_E_NOENT);
    CHECK(fsck_ok(v, "errors"));

    /* Rename: same directory, case-only, across directories, replacing a
     * file, refusing directory cycles and a directory over a file. */
    CHECK(tfs_rename(v, "Users/a.txt", 11, "Users/b.txt", 11, 0, 0) == 0);
    CHECK(tfs_lookup(v, "Users/a.txt", 11, &st) == TFS_E_NOENT && tfs_lookup(v, "Users/b.txt", 11, &st) == 0 &&
          st.ino == a);
    CHECK(tfs_rename(v, "Users/b.txt", 11, "Users/B.TXT", 11, 0, 0) == 0);
    char name[256];
    int found_upper = 0;
    TfsStat ud;
    CHECK(tfs_lookup(v, "Users", 5, &ud) == 0);
    for (u32 i = 0; tfs_readdir(v, ud.ino, i, &st, name, sizeof(name)) == 1; i++) found_upper |= !strcmp(name, "B.TXT");
    CHECK(found_upper);
    CHECK(tfs_create(v, "Users/sub", 9, TFS_DIR, 1, &st) == 0);
    CHECK(tfs_rename(v, "Users/B.TXT", 11, "Users/sub/c.txt", 15, 0, 0) == 0);
    CHECK(cat(v, "Users/sub/c.txt", buf, 4) == 4 && buf[0] == 'a');
    CHECK(put(v, "Users/d.txt", "ddd", 3) == 0);
    CHECK(tfs_rename(v, "Users/d.txt", 11, "Users/sub/c.txt", 15, 0, 0) == 0); /* replaces */
    CHECK(cat(v, "Users/sub/c.txt", buf, 10) == 3 && buf[0] == 'd');
    CHECK(tfs_rename(v, "Users", 5, "Users/sub/x", 11, 0, 0) == TFS_E_PATH); /* into itself */
    CHECK(tfs_rename(v, "Users/sub", 9, "Users/sub/c.txt", 15, 0, 0) == TFS_E_PATH);
    CHECK(put(v, "Users/e.txt", "e", 1) == 0);
    CHECK(tfs_rename(v, "Users/sub", 9, "Users/e.txt", 11, 0, 0) == TFS_E_EXIST);
    CHECK(tfs_rename(v, "Users/missing", 13, "Users/z", 7, 0, 0) == TFS_E_NOENT);
    CHECK(tfs_rename(v, "", 0, "Users/z", 7, 0, 0) == TFS_E_BUSY);
    CHECK(fsck_ok(v, "rename"));

    /* The busy callback protects open inodes. */
    TfsStat est;
    CHECK(tfs_lookup(v, "Users/e.txt", 11, &est) == 0);
    u32 busy_ino = est.ino;
    int busy(void *ctx, u32 ino);
    CHECK(tfs_remove(v, "Users/e.txt", 11, busy, &busy_ino) == TFS_E_BUSY);
    CHECK(tfs_rename(v, "Users/big.bin", 13, "Users/e.txt", 11, busy, &busy_ino) == TFS_E_BUSY);
    CHECK(tfs_remove(v, "Users/e.txt", 11, 0, 0) == 0);

    /* A directory growing past one block, then emptied and removed. */
    CHECK(tfs_create(v, "many", 4, TFS_DIR, 1, &st) == 0);
    char path[300];
    for (int i = 0; i < 300; i++) {
        snprintf(path, sizeof(path), "many/file-with-a-longer-name-%03d.txt", i);
        if (put(v, path, path, (u64)slen(path)) != 0) {
            CHECK(0);
            break;
        }
    }
    TfsStat ms;
    CHECK(tfs_lookup(v, "many", 4, &ms) == 0);
    u32 count = 0;
    while (tfs_readdir(v, ms.ino, count, &st, name, sizeof(name)) == 1) count++;
    CHECK(count == 300);
    CHECK(cat(v, "many/FILE-WITH-A-LONGER-NAME-123.TXT", buf, 100) == 36 && !memcmp(buf, "many/file-with-a-longer-name-123", 32));
    for (int i = 0; i < 300; i += 2) {
        snprintf(path, sizeof(path), "many/file-with-a-longer-name-%03d.txt", i);
        CHECK(tfs_remove(v, path, (u64)slen(path), 0, 0) == 0);
    }
    for (int i = 0; i < 150; i++) {
        snprintf(path, sizeof(path), "many/new%d", i); /* reuse freed slots */
        CHECK(put(v, path, "n", 1) == 0);
    }
    CHECK(fsck_ok(v, "big directory"));
    /* Cookies (0.16.7): the same entries as by index, in the same order... */
    u32 cookie = 0, next = 0, idx = 0, all_same = 1;
    char name2[256];
    while (tfs_readdir_cookie(v, ms.ino, cookie, &st, name, sizeof(name), &next) == 1) {
        if (tfs_readdir(v, ms.ino, idx, &st, name2, sizeof(name2)) != 1 || strcmp(name, name2)) all_same = 0;
        CHECK(next > cookie);
        cookie = next;
        idx++;
    }
    CHECK(all_same && idx == 300);
    /* ...and removing each entry as it is listed still visits every entry
     * exactly once (an index would skip one after each removal). */
    u32 removed = 0;
    cookie = 0;
    while (tfs_readdir_cookie(v, ms.ino, cookie, &st, name, sizeof(name), &next) == 1) {
        snprintf(path, sizeof(path), "many/%s", name);
        if (tfs_remove(v, path, (u64)slen(path), 0, 0) != 0) {
            CHECK(0);
            break;
        }
        removed++;
        cookie = next;
    }
    CHECK(removed == 300);
    CHECK(tfs_readdir(v, ms.ino, 0, &st, name, sizeof(name)) == 0);
    CHECK(tfs_remove(v, "many", 4, 0, 0) == 0);
    CHECK(fsck_ok(v, "emptied directory"));
    free(buf);
}

int busy(void *ctx, u32 ino) { return *(u32 *)ctx == ino; }

static void test_full(void) {
    TfsVol *v = &g_v;
    TfsStat st;
    u8 *chunk = malloc(1 << 20);
    memset(chunk, 0xAB, 1 << 20);
    TfsCheck before;
    CHECK(tfs_fsck(v, &before) == 0);
    CHECK(tfs_create(v, "fill", 4, TFS_FILE, 1, &st) == 0);
    u64 off = 0;
    i64 rc = 0;
    while ((rc = tfs_write(v, st.ino, off, chunk, 1 << 20)) > 0) off += 1 << 20;
    CHECK(rc == TFS_E_NOSPC);
    /* A failed transaction leaves nothing behind. */
    CHECK(fsck_ok(v, "disk full"));
    TfsStat fs;
    CHECK(tfs_stat(v, st.ino, &fs) == 0 && fs.size == off);
    /* Smaller writes still fit until the last block. */
    while (tfs_write(v, st.ino, off, chunk, 4096) == 4096) off += 4096;
    CHECK(fsck_ok(v, "disk full, small"));
    CHECK(tfs_remove(v, "fill", 4, 0, 0) == 0);
    TfsCheck after;
    CHECK(tfs_fsck(v, &after) == 0 && after.used_blocks == before.used_blocks);
    free(chunk);
}

/* Snapshot of everything a test cares about, to compare states. */
typedef struct {
    char text[8192];
    int n;
} Model;

static void model_dir(TfsVol *v, u32 dir, const char *prefix, Model *m) {
    char name[256];
    TfsStat st;
    for (u32 i = 0; tfs_readdir(v, dir, i, &st, name, sizeof(name)) == 1; i++) {
        char path[512];
        snprintf(path, sizeof(path), "%s/%s", prefix, name);
        if (st.type == TFS_DIR) {
            m->n += snprintf(m->text + m->n, sizeof(m->text) - (size_t)m->n, "D %s\n", path);
            model_dir(v, st.ino, path, m);
        } else {
            static u8 buf[256 << 10];
            i64 got = tfs_read(v, st.ino, 0, buf, sizeof(buf));
            u32 sum = got > 0 ? tfs_crc32(buf, (u64)got) : 0;
            m->n += snprintf(m->text + m->n, sizeof(m->text) - (size_t)m->n, "F %s %llu %08x\n", path,
                             (unsigned long long)st.size, sum);
        }
    }
}

/* The live tree, then the snapshot list (names and the scheduled one). */
static void model(TfsVol *v, Model *m) {
    m->n = 0;
    m->text[0] = 0;
    model_dir(v, TFS_ROOT_INO, "", m);
    TfsSnapInfo si;
    for (u32 i = 0; tfs_snap_list(v, i, &si) == 1; i++) {
        m->n += snprintf(m->text + m->n, sizeof(m->text) - (size_t)m->n, "S %s%s%s %u\n", si.name,
                         si.scheduled ? " scheduled" : "", si.trial ? " trial" : "", si.trial_left);
    }
}

static void model_tree(TfsVol *v, Model *m) {
    m->n = 0;
    m->text[0] = 0;
    model_dir(v, TFS_ROOT_INO, "", m);
}

static u64 snap_id(TfsVol *v, const char *name) {
    TfsSnapInfo si;
    return tfs_snap_find(v, name, (u64)slen(name), &si) == 0 ? si.id : 0;
}

typedef int (*Op)(TfsVol *v);
static int op_create(TfsVol *v) {
    TfsStat st;
    return tfs_create(v, "crash/new.bin", 13, TFS_FILE, 1, &st);
}
static int op_bigwrite(TfsVol *v) {
    static u8 data[60000];
    for (u32 i = 0; i < sizeof(data); i++) data[i] = pat(i, 3);
    TfsStat st;
    int rc = tfs_lookup(v, "crash/existing.bin", 18, &st);
    if (rc) return rc;
    i64 w = tfs_write(v, st.ino, 1000, data, sizeof(data));
    return w < 0 ? (int)w : 0;
}
static int op_rename(TfsVol *v) { return tfs_rename(v, "crash/existing.bin", 18, "crash/moved/renamed.bin", 23, 0, 0); }
static int op_remove(TfsVol *v) { return tfs_remove(v, "crash/existing.bin", 18, 0, 0); }
static int op_truncate(TfsVol *v) {
    TfsStat st;
    int rc = tfs_lookup(v, "crash/existing.bin", 18, &st);
    return rc ? rc : tfs_truncate(v, st.ino, 5000);
}
static int op_mkdir(TfsVol *v) {
    TfsStat st;
    return tfs_create(v, "crash/moved/deeper", 18, TFS_DIR, 1, &st);
}

static int op_snap_create(TfsVol *v) { return tfs_snap_create(v, "crash-new", 9, 0); }
static int op_snap_delete(TfsVol *v) {
    u64 id = snap_id(v, "crashbase");
    return id ? tfs_snap_delete(v, id) : TFS_E_NOENT;
}
static int op_snap_rollback(TfsVol *v) {
    u64 id = snap_id(v, "crashbase");
    return id ? tfs_snap_rollback(v, id) : TFS_E_NOENT;
}
static int op_snap_schedule(TfsVol *v) {
    u64 id = snap_id(v, "crashbase");
    return id ? tfs_snap_schedule(v, id) : TFS_E_NOENT;
}

static int op_snap_trial(TfsVol *v) {
    u64 id = snap_id(v, "crashbase");
    return id ? tfs_snap_trial(v, id, 3) : TFS_E_NOENT;
}

__attribute__((unused)) static void test_crash(void) {
    /* Base state for every crash run. */
    TfsVol *v = &g_v;
    TfsStat st;
    CHECK(tfs_create(v, "crash", 5, TFS_DIR, 1, &st) == 0);
    CHECK(tfs_create(v, "crash/moved", 11, TFS_DIR, 1, &st) == 0);
    static u8 seed[70000];
    for (u32 i = 0; i < sizeof(seed); i++) seed[i] = pat(i, 99);
    CHECK(put(v, "crash/existing.bin", seed, sizeof(seed)) == 0);
    /* A snapshot the live tree has moved away from: every operation below
     * runs with held blocks around, and rollback has something to undo. */
    CHECK(tfs_snap_create(v, "crashbase", 9, 0) == 0);
    CHECK(put(v, "crash/after.txt", "after the snapshot", 18) == 0);
    TfsStat ex;
    CHECK(tfs_lookup(v, "crash/existing.bin", 18, &ex) == 0 && tfs_write(v, ex.ino, 30000, "changed", 7) == 7);
    u8 *base = malloc(g_disk.bytes);
    memcpy(base, g_disk.img, g_disk.bytes);

    struct {
        const char *name;
        Op op;
    } ops[] = {{"create", op_create}, {"write", op_bigwrite}, {"rename", op_rename},
               {"remove", op_remove}, {"truncate", op_truncate}, {"mkdir", op_mkdir},
               {"snap", op_snap_create}, {"unsnap", op_snap_delete}, {"rollback", op_snap_rollback},
               {"schedule", op_snap_schedule}, {"trial", op_snap_trial}};
    for (u32 k = 0; k < sizeof(ops) / sizeof(ops[0]); k++) {
        /* Reference: the full operation, to know the "after" state and how
         * many sector writes it takes. */
        Disk ref = {malloc(g_disk.bytes), g_disk.bytes, -1, 0, 0, 0};
        memcpy(ref.img, base, g_disk.bytes);
        TfsDev rd = dev_of(&ref);
        TfsVol *rv = calloc(1, sizeof(TfsVol));
        CHECK(tfs_mount(rv, &rd, 0, g_disk.bytes / 512, 1) == 0);
        Model before, after, got;
        model(rv, &before);
        CHECK(ops[k].op(rv) == 0);
        model(rv, &after);
        long total = ref.writes;
        tfs_unmount(rv);
        int bad = 0, olds = 0, news = 0;
        for (long cut = 0; cut <= total; cut++) {
            Disk d = {ref.img, g_disk.bytes, cut, 0, 0, 0};
            memcpy(d.img, base, g_disk.bytes);
            TfsDev dd = dev_of(&d);
            TfsVol *cv = calloc(1, sizeof(TfsVol));
            if (tfs_mount(cv, &dd, 0, g_disk.bytes / 512, 1) != 0) {
                bad++;
                free(cv);
                continue;
            }
            int rc = ops[k].op(cv);
            tfs_unmount(cv);
            /* Power returns: mount what is on the disk (read-only, so a
             * scheduled rollback is seen as scheduled, not applied). */
            d.budget = -1;
            memset(cv, 0, sizeof(*cv));
            if (tfs_mount(cv, &dd, 0, g_disk.bytes / 512, 0) != 0 || !fsck_ok(cv, ops[k].name)) {
                bad++;
                free(cv);
                continue;
            }
            model(cv, &got);
            if (!strcmp(got.text, before.text)) olds++;
            else if (!strcmp(got.text, after.text)) news++;
            else bad++;
            /* With every write landed the new state must be there (the
             * flush after the last write still fails: the power is cut). */
            if (cut == total && strcmp(got.text, after.text)) bad++;
            if (cut < total && rc == 0) bad++; /* a lost write must be reported */
            tfs_unmount(cv);
            free(cv);
        }
        printf("  crash %-9s %ld cut points: %d old, %d new, %d bad\n", ops[k].name, total + 1, olds, news, bad);
        CHECK(bad == 0 && olds > 0 && news > 0);
        free(ref.img);
        free(rv);
    }
    memcpy(g_disk.img, base, g_disk.bytes);
    free(base);
}

static void test_mount_and_corruption(void) {
    Disk d = {malloc(g_disk.bytes), g_disk.bytes, -1, 0, 0, 0};
    TfsDev dev = dev_of(&d);
    TfsVol *v = calloc(1, sizeof(TfsVol));
    /* Read-only mounts refuse every change. */
    memcpy(d.img, g_disk.img, g_disk.bytes);
    CHECK(tfs_mount(v, &dev, 0, d.bytes / 512, 0) == 0);
    TfsStat st;
    CHECK(tfs_create(v, "x", 1, TFS_FILE, 0, &st) == TFS_E_ROFS && tfs_remove(v, "crash/existing.bin", 18, 0, 0) == TFS_E_ROFS);
    tfs_unmount(v);
    /* Both superblocks damaged: not TweakFS. One damaged: the other wins. */
    d.img[100] ^= 1;
    d.img[4096 + 100] ^= 1;
    CHECK(tfs_mount(v, &dev, 0, d.bytes / 512, 1) == TFS_E_NOTTFS);
    memcpy(d.img, g_disk.img, g_disk.bytes);
    TfsSuper s0, s1;
    memcpy(&s0, d.img, 4096);
    memcpy(&s1, d.img + 4096, 4096);
    int newer = s1.generation > s0.generation ? 1 : 0;
    d.img[newer * 4096 + 300] ^= 1; /* corrupt the newer one */
    CHECK(tfs_mount(v, &dev, 0, d.bytes / 512, 1) == 0 &&
          v->sb.generation == (newer ? s0.generation : s1.generation));
    tfs_unmount(v);
    /* fsck notices damage it should: a bitmap bit, a shared block, a bad
     * directory entry. */
    memcpy(d.img, g_disk.img, g_disk.bytes);
    CHECK(tfs_mount(v, &dev, 0, d.bytes / 512, 1) == 0);
    TfsCheck c;
    CHECK(tfs_fsck(v, &c) == 0);
    u64 last = v->blocks - 1; /* free in a mostly empty volume */
    u64 bmb = v->sb.bmap.direct[last / (4096 * 8)];
    tfs_unmount(v);
    d.img[bmb * 4096 + (last % 32768) / 8] ^= (u8)(1 << (last % 8));
    CHECK(tfs_mount(v, &dev, 0, d.bytes / 512, 1) == 0 && tfs_fsck(v, &c) != 0 && c.why);
    tfs_unmount(v);
    memcpy(d.img, g_disk.img, g_disk.bytes);
    CHECK(tfs_mount(v, &dev, 0, d.bytes / 512, 1) == 0);
    TfsStat hs;
    CHECK(tfs_lookup(v, "TweakOS/System/hello.txt", 24, &hs) == 0);
    TfsInode hello;
    u64 itab_blk = v->sb.itab.direct[hs.ino / 16];
    memcpy(&hello, d.img + itab_blk * 4096 + (hs.ino % 16) * 256, 256);
    TfsInode corrupt = hello;
    corrupt.direct[0] = v->sb.itab.direct[0]; /* share the inode table's block */
    tfs_unmount(v);
    memcpy(d.img + itab_blk * 4096 + (hs.ino % 16) * 256, &corrupt, 256);
    CHECK(tfs_mount(v, &dev, 0, d.bytes / 512, 1) == 0 && tfs_fsck(v, &c) != 0);
    tfs_unmount(v);
    corrupt = hello;
    corrupt.direct[0] = v->blocks + 5; /* out of range */
    memcpy(d.img + itab_blk * 4096 + (hs.ino % 16) * 256, &corrupt, 256);
    CHECK(tfs_mount(v, &dev, 0, d.bytes / 512, 1) == 0);
    u8 b[16];
    CHECK(tfs_read(v, hs.ino, 0, b, 6) == TFS_E_CORRUPT && tfs_fsck(v, &c) != 0);
    tfs_unmount(v);
    /* v2: a held bit for a block no snapshot uses, and a snapshot naming a
     * block out of range, are both caught. */
    memcpy(d.img, g_disk.img, g_disk.bytes);
    CHECK(tfs_mount(v, &dev, 0, d.bytes / 512, 1) == 0 && v->sb.snap_count == 1 && v->sb.held.direct[0]);
    u64 hb = v->sb.held.direct[0];
    u64 snb = v->sb.snaps.direct[0];
    tfs_unmount(v);
    d.img[hb * 4096 + (last % 32768) / 8] ^= (u8)(1 << (last % 8));
    CHECK(tfs_mount(v, &dev, 0, d.bytes / 512, 1) == 0 && tfs_fsck(v, &c) != 0 && c.why);
    tfs_unmount(v);
    memcpy(d.img, g_disk.img, g_disk.bytes);
    TfsSnap rec;
    memcpy(&rec, d.img + snb * 4096, sizeof(rec));
    CHECK(rec.id != 0);
    rec.itab.direct[0] = v->blocks + 9;
    memcpy(d.img + snb * 4096, &rec, sizeof(rec));
    CHECK(tfs_mount(v, &dev, 0, d.bytes / 512, 1) == 0 && tfs_fsck(v, &c) != 0 && c.why);
    tfs_unmount(v);
    /* I/O errors stop writes and leave the disk consistent. */
    memcpy(d.img, g_disk.img, g_disk.bytes);
    CHECK(tfs_mount(v, &dev, 0, d.bytes / 512, 1) == 0);
    d.budget = 3;
    CHECK(put(v, "io.txt", "x", 1) == TFS_E_IO && !v->writable);
    CHECK(tfs_create(v, "io2", 3, TFS_FILE, 0, &st) == TFS_E_ROFS);
    d.budget = -1;
    tfs_unmount(v);
    CHECK(tfs_mount(v, &dev, 0, d.bytes / 512, 1) == 0 && fsck_ok(v, "io error"));
    tfs_unmount(v);
    free(v);
    free(d.img);
}

static u64 used_blocks(TfsVol *v) {
    TfsCheck c;
    return tfs_fsck(v, &c) == 0 ? c.used_blocks : 0;
}

static void test_snapshots(void) {
    TfsVol *v = &g_v;
    TfsStat st;
    TfsSnapInfo si;
    Model m0, m1, m2, got;
    u8 *buf = malloc(1 << 20);
    CHECK(tfs_create(v, "snap", 4, TFS_DIR, 1, &st) == 0);
    CHECK(put(v, "snap/a.txt", "version one", 11) == 0);
    for (u32 i = 0; i < (1 << 20); i++) buf[i] = pat(i, 11);
    CHECK(put(v, "snap/big.bin", buf, 600000) == 0);
    u64 used0 = used_blocks(v);
    model_tree(v, &m0);

    /* Taking a snapshot copies nothing. */
    u64 id1 = 0;
    CHECK(tfs_snap_create(v, "one", 3, &id1) == 0 && id1 != 0);
    CHECK(v->sb.version == 2);
    CHECK(used_blocks(v) <= used0 + 4); /* the held map and the table only */
    CHECK(fsck_ok(v, "snapshot"));
    CHECK(tfs_snap_create(v, "ONE", 3, 0) == TFS_E_EXIST); /* names are case-insensitive */
    CHECK(tfs_snap_create(v, "", 0, 0) == TFS_E_PATH && tfs_snap_create(v, "a/b", 3, 0) == TFS_E_PATH);
    char longn[80];
    memset(longn, 's', sizeof(longn));
    CHECK(tfs_snap_create(v, longn, 64, 0) == TFS_E_PATH);
    CHECK(tfs_snap_list(v, 0, &si) == 1 && si.id == id1 && !strcmp(si.name, "one") && si.blocks > 0 &&
          si.time == fixed_now() && !si.scheduled && tfs_snap_list(v, 1, &si) == 0);
    CHECK(tfs_snap_find(v, "One", 3, &si) == 0 && si.id == id1 && tfs_snap_find(v, "two", 3, &si) == TFS_E_NOENT);

    /* Change everything: the snapshot keeps the old blocks. */
    CHECK(put(v, "snap/a.txt", "version two!", 12) == 0);
    for (u32 i = 0; i < 600000; i++) buf[i] = pat(i, 12);
    CHECK(put(v, "snap/big.bin", buf, 600000) == 0);
    CHECK(tfs_remove(v, "Users", 5, 0, 0) == TFS_E_NOTEMPTY);
    CHECK(tfs_create(v, "snap/newdir", 11, TFS_DIR, 1, &st) == 0);
    CHECK(tfs_rename(v, "snap/a.txt", 10, "snap/newdir/a2.txt", 18, 0, 0) == 0);
    CHECK(fsck_ok(v, "changes over a snapshot"));
    u64 used1 = used_blocks(v);
    CHECK(used1 >= used0 + 600000 / 4096); /* both versions of big.bin exist */
    model_tree(v, &m1);
    u64 id2 = 0;
    CHECK(tfs_snap_create(v, "two", 3, &id2) == 0 && id2 == id1 + 1);

    /* Rollback reproduces the snapshot exactly, and the snapshot survives
     * changes made after the rollback. */
    CHECK(tfs_snap_rollback(v, id1) == 0);
    model_tree(v, &got);
    CHECK(!strcmp(got.text, m0.text));
    CHECK(fsck_ok(v, "rollback"));
    CHECK(put(v, "snap/a.txt", "after rollback", 14) == 0);
    CHECK(tfs_remove(v, "snap/big.bin", 12, 0, 0) == 0);
    CHECK(fsck_ok(v, "changes after rollback"));
    CHECK(tfs_snap_rollback(v, id1) == 0);
    model_tree(v, &got);
    CHECK(!strcmp(got.text, m0.text));
    CHECK(tfs_snap_rollback(v, id2) == 0);
    model_tree(v, &got);
    CHECK(!strcmp(got.text, m1.text));
    CHECK(cat(v, "snap/newdir/a2.txt", buf, 100) == 12 && !memcmp(buf, "version two!", 12));
    CHECK(tfs_snap_rollback(v, 999) == TFS_E_NOENT && tfs_snap_delete(v, 999) == TFS_E_NOENT);

    /* Deleting snapshots gives the space back once nothing references it. */
    CHECK(tfs_snap_delete(v, id1) == 0);
    CHECK(fsck_ok(v, "delete one"));
    CHECK(tfs_snap_find(v, "one", 3, &si) == TFS_E_NOENT);
    CHECK(tfs_snap_rollback(v, id2) == 0); /* the other one is intact */
    model_tree(v, &got);
    CHECK(!strcmp(got.text, m1.text));
    CHECK(tfs_snap_delete(v, id2) == 0);
    CHECK(fsck_ok(v, "delete all"));
    TfsCheck c;
    CHECK(tfs_fsck(v, &c) == 0 && c.snapshots == 0 && c.held_blocks == 0 && v->sb.held.type == 0 &&
          v->sb.snaps.type == 0);
    CHECK(c.used_blocks <= used0 + 8); /* the old big.bin is gone */
    model_tree(v, &got);
    CHECK(!strcmp(got.text, m1.text));

    /* A rollback scheduled for the next mount. */
    model_tree(v, &m2);
    u64 id3 = 0;
    CHECK(tfs_snap_create(v, "boot", 4, &id3) == 0);
    CHECK(put(v, "snap/later.txt", "made after the boot snapshot", 28) == 0);
    CHECK(tfs_snap_schedule(v, 12345) == TFS_E_NOENT);
    CHECK(tfs_snap_schedule(v, id3) == 0 && v->sb.rollback_to == id3);
    CHECK(tfs_snap_list(v, 0, &si) == 1 && si.scheduled);
    CHECK(tfs_snap_delete(v, id3) == TFS_E_BUSY);
    CHECK(fsck_ok(v, "scheduled"));
    CHECK(tfs_snap_schedule(v, 0) == 0 && v->sb.rollback_to == 0); /* cancel */
    CHECK(tfs_snap_schedule(v, id3) == 0);
    TfsDev dev = dev_of(&g_disk);
    tfs_unmount(v);
    CHECK(tfs_mount(v, &dev, 0, g_disk.bytes / 512, 1) == 0);
    CHECK(v->boot_rollback == id3 && v->boot_rollback_rc == 0 && v->sb.rollback_to == 0);
    model_tree(v, &got);
    CHECK(!strcmp(got.text, m2.text));
    CHECK(fsck_ok(v, "boot rollback"));
    tfs_unmount(v);
    CHECK(tfs_mount(v, &dev, 0, g_disk.bytes / 512, 1) == 0 && v->boot_rollback == 0); /* only once */
    /* A read-only mount leaves the schedule alone. */
    CHECK(tfs_snap_schedule(v, id3) == 0);
    tfs_unmount(v);
    CHECK(tfs_mount(v, &dev, 0, g_disk.bytes / 512, 0) == 0 && v->boot_rollback == 0 && v->sb.rollback_to == id3);
    tfs_unmount(v);
    CHECK(tfs_mount(v, &dev, 0, g_disk.bytes / 512, 1) == 0 && v->boot_rollback == id3);
    CHECK(tfs_snap_delete(v, id3) == 0 && fsck_ok(v, "after boot rollback"));

    /* The table limit, and slots reused after deletes. */
    char name[16];
    int made = 0;
    for (u32 i = 0; i < TFS_SNAP_MAX; i++) {
        snprintf(name, sizeof(name), "s%u", i);
        made += tfs_snap_create(v, name, (u64)slen(name), 0) == 0;
    }
    CHECK(made == (int)TFS_SNAP_MAX && tfs_snap_create(v, "extra", 5, 0) == TFS_E_NOSPC);
    CHECK(fsck_ok(v, "full snapshot table"));
    CHECK(tfs_snap_delete(v, snap_id(v, "s7")) == 0 && tfs_snap_create(v, "extra", 5, 0) == 0);
    for (u32 i = 0; tfs_snap_list(v, 0, &si) == 1 && i < 100; i++) {
        if (tfs_snap_delete(v, si.id) != 0) {
            CHECK(0);
            break;
        }
    }
    CHECK(tfs_snap_list(v, 0, &si) == 0 && fsck_ok(v, "emptied snapshot table"));

    /* A snapshot keeps space allocated: removing a file under it frees
     * nothing until the snapshot goes. */
    CHECK(tfs_snap_create(v, "hold", 4, 0) == 0);
    u64 before = used_blocks(v);
    CHECK(tfs_remove(v, "snap/big.bin", 12, 0, 0) == 0);
    CHECK(used_blocks(v) >= before - 2);
    CHECK(tfs_snap_delete(v, snap_id(v, "hold")) == 0);
    CHECK(used_blocks(v) + 600000 / 4096 <= before);
    CHECK(fsck_ok(v, "hold"));
    free(buf);
}

static void remount(TfsVol *v, int writable) {
    TfsDev dev = dev_of(&g_disk);
    tfs_unmount(v);
    if (tfs_mount(v, &dev, 0, g_disk.bytes / 512, writable) != 0) {
        printf("FAIL: remount\n");
        failed++;
    }
}

/* Boot trials: unconfirmed boots fall back, a confirmed boot ends it. */
static void test_trials(void) {
    TfsVol *v = &g_v;
    TfsStat st;
    TfsSnapInfo si;
    u8 buf[64];
    CHECK(put(v, "trial.txt", "known good", 10) == 0);
    u64 id = 0;
    CHECK(tfs_snap_create(v, "good", 4, &id) == 0);
    CHECK(put(v, "trial.txt", "the update", 10) == 0);
    CHECK(tfs_snap_trial(v, id, 0) == TFS_E_PATH && tfs_snap_trial(v, id, TFS_TRIAL_MAX + 1) == TFS_E_PATH);
    CHECK(tfs_snap_trial(v, 999, 1) == TFS_E_NOENT);
    CHECK(tfs_boot_confirm(v) == 0); /* nothing to confirm */

    /* Two boots allowed, neither confirms: the third mount falls back. */
    CHECK(tfs_snap_trial(v, id, 2) == 0);
    CHECK(tfs_snap_find(v, "good", 4, &si) == 0 && si.trial && si.trial_left == 2 && !si.scheduled);
    CHECK(tfs_snap_delete(v, id) == TFS_E_BUSY);
    CHECK(fsck_ok(v, "trial armed"));
    remount(v, 0); /* read-only mounts do not count */
    CHECK(v->boot_trial_left == -1 && v->sb.trial_left == 2);
    remount(v, 1);
    CHECK(v->boot_trial_left == 1 && !v->boot_rollback && cat(v, "trial.txt", buf, 64) == 10 && !memcmp(buf, "the update", 10));
    remount(v, 1);
    CHECK(v->boot_trial_left == 0 && !v->boot_rollback);
    CHECK(fsck_ok(v, "trial boots"));
    remount(v, 1);
    CHECK(v->boot_trial_failed && v->boot_rollback == id && v->boot_rollback_rc == 0 && v->boot_trial_left == -1);
    CHECK(cat(v, "trial.txt", buf, 64) == 10 && !memcmp(buf, "known good", 10));
    CHECK(v->sb.trial_snap == 0 && v->sb.trial_left == 0);
    CHECK(fsck_ok(v, "trial fell back"));
    remount(v, 1);
    CHECK(!v->boot_rollback && v->boot_trial_left == -1); /* once */

    /* A confirmed trial keeps the new state. */
    CHECK(put(v, "trial.txt", "update two", 10) == 0);
    CHECK(tfs_snap_trial(v, id, 1) == 0);
    remount(v, 1);
    CHECK(v->boot_trial_left == 0);
    CHECK(tfs_boot_confirm(v) == 1 && tfs_boot_confirm(v) == 0);
    remount(v, 1);
    CHECK(!v->boot_rollback && v->boot_trial_left == -1 && cat(v, "trial.txt", buf, 64) == 10 &&
          !memcmp(buf, "update two", 10));

    /* Any rollback ends a trial; ending one explicitly works too. */
    CHECK(tfs_snap_trial(v, id, 3) == 0 && tfs_snap_rollback(v, id) == 0 && v->sb.trial_snap == 0);
    CHECK(tfs_snap_trial(v, id, 3) == 0 && tfs_snap_trial(v, 0, 0) == 0 && v->sb.trial_snap == 0);
    /* A scheduled rollback wins over a trial at the same mount. */
    u64 id2 = 0;
    CHECK(tfs_snap_create(v, "other", 5, &id2) == 0);
    CHECK(tfs_snap_trial(v, id, 1) == 0 && tfs_snap_schedule(v, id2) == 0);
    remount(v, 1);
    CHECK(v->boot_rollback == id2 && !v->boot_trial_failed && v->sb.trial_snap == 0 && v->sb.rollback_to == 0);
    CHECK(tfs_lookup(v, "trial.txt", 9, &st) == 0);
    CHECK(tfs_snap_delete(v, id) == 0 && tfs_snap_delete(v, id2) == 0 && tfs_remove(v, "trial.txt", 9, 0, 0) == 0);
    CHECK(fsck_ok(v, "trials done"));
}

/* Random operations against a model, with snapshots taken, rolled back to
 * and deleted along the way; fsck after every step. */
static void test_snapshot_fuzz(void) {
    TfsVol *v = &g_v;
    static Model saved[8];
    static char names[8][8];
    int live[8] = {0};
    u32 rng = 12345;
#define RND() (rng = rng * 1103515245u + 12345u, (rng >> 8))
    TfsStat st;
    CHECK(tfs_create(v, "fz", 2, TFS_DIR, 1, &st) == 0);
    static u8 data[20000];
    int bad = 0, rollbacks = 0;
    for (int step = 0; step < 400 && !bad; step++) {
        u32 op = RND() % 10;
        char path[32];
        snprintf(path, sizeof(path), "fz/f%u", RND() % 12);
        int rc = 0;
        if (op < 4) {
            u32 n = RND() % sizeof(data);
            for (u32 i = 0; i < n; i++) data[i] = pat(i, (u32)step);
            rc = put(v, path, data, n);
        } else if (op < 5) {
            rc = tfs_remove(v, path, (u64)slen(path), 0, 0);
            rc = rc == TFS_E_NOENT ? 0 : rc;
        } else if (op < 6) {
            rc = tfs_lookup(v, path, (u64)slen(path), &st);
            rc = rc == TFS_E_NOENT ? 0 : rc ? rc : tfs_truncate(v, st.ino, RND() % 9000);
        } else if (op < 8) {
            u32 k = RND() % 8;
            if (!live[k]) {
                snprintf(names[k], sizeof(names[k]), "z%u", k);
                rc = tfs_snap_create(v, names[k], (u64)slen(names[k]), 0);
                model_tree(v, &saved[k]);
                live[k] = 1;
            } else {
                rc = tfs_snap_rollback(v, snap_id(v, names[k]));
                Model got;
                model_tree(v, &got);
                bad |= strcmp(got.text, saved[k].text) != 0;
                rollbacks++;
            }
        } else if (op < 9) {
            u32 k = RND() % 8;
            if (live[k]) {
                rc = tfs_snap_delete(v, snap_id(v, names[k]));
                live[k] = 0;
            }
        } else {
            rc = put(v, "fz/big", data, sizeof(data));
        }
        if (rc) {
            printf("  fuzz step %d op %u: %s\n", step, op, tfs_strerror(rc));
            bad = 1;
        }
        if (!fsck_ok(v, "fuzz step")) bad = 1;
    }
#undef RND
    printf("  snapshot fuzz: %d rollbacks\n", rollbacks);
    CHECK(!bad && rollbacks > 5);
    TfsSnapInfo si;
    while (tfs_snap_list(v, 0, &si) == 1) {
        if (tfs_snap_delete(v, si.id)) break;
    }
    CHECK(tfs_snap_list(v, 0, &si) == 0 && fsck_ok(v, "fuzz cleanup"));
}

static void watchdog(int sig) {
    (void)sig;
    static const char msg[] = "FAIL: TweakFS host harness watchdog (hang)\n";
    (void)!write(1, msg, sizeof(msg) - 1);
    _exit(2);
}

/* A volume written onto a bigger disk grows to fill it (0.20.1): the new
 * space is a hole in the bitmap, the counts go up, everything still checks,
 * and the new space really holds data. A power cut at every write of the
 * grow leaves the old size or the new one, never a broken volume. */
static void test_grow(void) {
    u64 small = g_disk.bytes;
    u64 big = small * 5 + 12345 * 512; /* not a whole bitmap block */
    Disk d = {calloc(1, big), big, -1, 0, 0, 0};
    memcpy(d.img, g_disk.img, small);
    TfsDev dev = dev_of(&d);
    TfsVol *v = calloc(1, sizeof(TfsVol));
    CHECK(tfs_mount(v, &dev, 0, big / 512, 1) == 0);
    u64 ob = v->blocks, ofree = v->sb.free_blocks, was = 0;
    CHECK(ob == small / 4096);
    CHECK(tfs_grow(v, big / 512, &was) == 0 && was == ob && v->blocks == big / 4096);
    CHECK(v->sb.free_blocks == ofree + (big / 4096 - ob));
    CHECK(fsck_ok(v, "grow"));
    u64 again = 0;
    CHECK(tfs_grow(v, big / 512, &again) == 0 && again == v->blocks); /* nothing to do */
    /* More than the old volume held, so it must land in the new space. */
    u64 n = small + (1 << 20);
    u8 *buf = malloc(n);
    for (u64 i = 0; i < n; i++) buf[i] = pat(i, 7);
    TfsStat st;
    CHECK(tfs_create(v, "Users/big.bin", 13, TFS_FILE, 0, &st) == 0);
    int wok = 1;
    for (u64 off = 0; off < n && wok; off += 1 << 20) {
        u64 len = n - off < (1 << 20) ? n - off : (1 << 20);
        wok = tfs_write(v, st.ino, off, buf + off, len) == (i64)len;
    }
    CHECK(wok && fsck_ok(v, "filling the grown space"));
    tfs_unmount(v);
    CHECK(tfs_mount(v, &dev, 0, big / 512, 1) == 0 && v->blocks == big / 4096 && fsck_ok(v, "remount"));
    u8 *back = malloc(n);
    TfsStat bs;
    CHECK(tfs_lookup(v, "Users/big.bin", 13, &bs) == 0 && tfs_read(v, bs.ino, 0, back, n) == (i64)n &&
          memcmp(back, buf, n) == 0);
    tfs_unmount(v);
    free(back);
    free(buf);
    /* Power cuts. */
    Disk ref = {calloc(1, big), big, -1, 0, 0, 0};
    memcpy(ref.img, g_disk.img, small);
    TfsDev rd = dev_of(&ref);
    CHECK(tfs_mount(v, &rd, 0, big / 512, 1) == 0 && tfs_grow(v, big / 512, &was) == 0);
    long total = ref.writes;
    tfs_unmount(v);
    int olds = 0, news = 0, bad = 0;
    for (long cut = 0; cut <= total; cut++) {
        memset(d.img, 0, big);
        memcpy(d.img, g_disk.img, small);
        d.budget = cut;
        d.writes = 0;
        if (tfs_mount(v, &dev, 0, big / 512, 1) != 0) {
            bad++;
            continue;
        }
        tfs_grow(v, big / 512, &was);
        tfs_unmount(v);
        d.budget = -1;
        if (tfs_mount(v, &dev, 0, big / 512, 0) != 0 || !fsck_ok(v, "a cut grow")) {
            bad++;
            continue;
        }
        if (v->blocks == ob) olds++;
        else if (v->blocks == big / 4096) news++;
        else bad++;
        tfs_unmount(v);
    }
    printf("  grow %lu -> %lu blocks, %ld cut points: %d old, %d new, %d bad\n", (unsigned long)ob,
           (unsigned long)(big / 4096), total + 1, olds, news, bad);
    CHECK(bad == 0 && olds > 0 && news > 0);
    free(ref.img);
    free(d.img);
    free(v);
}

/* 0.21 batching: operations wait in one transaction for tfs_sync; one that
 * fails takes back only its own changes, not the pending ones before it. */
static void test_batch(void) {
    Disk d = {malloc(g_disk.bytes), g_disk.bytes, -1, 0, 0, 0};
    memcpy(d.img, g_disk.img, g_disk.bytes);
    TfsDev dd = dev_of(&d);
    TfsVol *v = calloc(1, sizeof(TfsVol));
    CHECK(tfs_mount(v, &dd, 0, d.bytes / 512, 1) == 0);
    tfs_batch(v, 1u << 20);
    TfsCheck before;
    CHECK(tfs_fsck(v, &before) == 0);
    long w0 = d.writes;
    TfsStat st;
    CHECK(put(v, "batch-a.txt", "first", 5) == 0);
    CHECK(tfs_create(v, "batch-dir", 9, TFS_DIR, 0, &st) == 0);
    CHECK(put(v, "batch-dir/b.txt", "bee", 3) == 0);
    CHECK(tfs_create(v, "batch-a.txt", 11, TFS_FILE, 1, &st) == TFS_E_EXIST);
    CHECK(tfs_remove(v, "batch-nothing", 13, 0, 0) == TFS_E_NOENT);
    CHECK(put(v, "batch-a.txt", "second", 6) == 0);
    /* Fill the disk inside the batch: the write that runs out of space
     * touches blocks the earlier operations own (the inode table, the
     * directory), and only it is undone. */
    u8 *chunk = malloc(1 << 20);
    memset(chunk, 0x5A, 1 << 20);
    CHECK(tfs_create(v, "batch-fill", 10, TFS_FILE, 1, &st) == 0);
    u64 off = 0;
    i64 rc;
    while ((rc = tfs_write(v, st.ino, off, chunk, 1 << 20)) > 0) off += 1 << 20;
    CHECK(rc == TFS_E_NOSPC);
    CHECK(d.writes == w0); /* nothing on the disk yet */
    CHECK(put(v, "batch-dir/c.txt", "sea", 3) == 0);
    CHECK(tfs_remove(v, "batch-fill", 10, 0, 0) == 0);
    u8 buf[16] = {0};
    CHECK(cat(v, "batch-a.txt", buf, sizeof buf) == 6 && !memcmp(buf, "second", 6));
    CHECK(tfs_sync(v) == 0 && d.writes > w0);
    tfs_unmount(v);
    /* What a fresh mount finds. */
    memset(v, 0, sizeof(*v));
    CHECK(tfs_mount(v, &dd, 0, d.bytes / 512, 0) == 0);
    CHECK(fsck_ok(v, "batch"));
    memset(buf, 0, sizeof buf);
    CHECK(cat(v, "batch-a.txt", buf, sizeof buf) == 6 && !memcmp(buf, "second", 6));
    memset(buf, 0, sizeof buf);
    CHECK(cat(v, "batch-dir/b.txt", buf, sizeof buf) == 3 && !memcmp(buf, "bee", 3));
    memset(buf, 0, sizeof buf);
    CHECK(cat(v, "batch-dir/c.txt", buf, sizeof buf) == 3 && !memcmp(buf, "sea", 3));
    CHECK(tfs_lookup(v, "batch-fill", 10, &st) == TFS_E_NOENT);
    TfsCheck after;
    CHECK(tfs_fsck(v, &after) == 0 && after.used_blocks > before.used_blocks);
    tfs_unmount(v);
    free(chunk);
    free(v);
    free(d.img);
}

int main(int argc, char **argv) {
    if (argc != 3) {
        printf("usage: %s in.img out.img\n", argv[0]);
        return 2;
    }
    signal(SIGALRM, watchdog);
    alarm(600);
    static u8 arena[64 << 20] __attribute__((aligned(16)));
    heap_init(arena, sizeof(arena), sizeof(arena), 0);
    FILE *f = fopen(argv[1], "rb");
    if (!f) return 2;
    fseek(f, 0, SEEK_END);
    g_disk.bytes = (u64)ftell(f);
    fseek(f, 0, SEEK_SET);
    g_disk.img = malloc(g_disk.bytes);
    if (fread(g_disk.img, 1, g_disk.bytes, f) != g_disk.bytes) return 2;
    fclose(f);
    g_disk.budget = -1;
    TfsDev dev = dev_of(&g_disk);
    CHECK(tfs_mount(&g_v, &dev, 0, g_disk.bytes / 512, 1) == 0);
    test_basic();
    test_full();
    test_snapshots();
    test_snapshot_fuzz();
    test_trials();
#ifndef TFS_BATCH_TEST
    test_crash(); /* counts each operation's own disk writes */
#endif
    test_batch();
    tfs_unmount(&g_v);
    test_mount_and_corruption();
    test_grow();
    CHECK(tfs_mount(&g_v, &dev, 0, g_disk.bytes / 512, 1) == 0);
    CHECK(put(&g_v, "Users/written-by-c.txt", "written by the C implementation\n", 32) == 0);
    tfs_unmount(&g_v);
    f = fopen(argv[2], "wb");
    if (!f || fwrite(g_disk.img, 1, g_disk.bytes, f) != g_disk.bytes) return 2;
    fclose(f);
    printf("TweakFS host: %d passed, %d failed\n", passed, failed);
    return failed != 0;
}

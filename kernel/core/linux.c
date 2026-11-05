#include "tweak/linux.h"

#include "tweak/accept.h"
#include "tweak/clock.h"
#include "tweak/console.h"
#include "tweak/heap.h"
#include "tweak/io.h"
#include "tweak/kproc.h"
#include "tweak/layout.h"
#include "tweak/string.h"
#include "tweak/timer.h"
#include "tweak/usercopy.h"
#include "tweak/vm.h"
#include "tweak/volume.h"

/* Linux x86_64 personality. Numbers below are the Linux table, not Tweak's.
 * Returns are Linux: 0 or a positive value, or -errno in 1..4095. The native
 * dispatcher never calls in here, and this file never returns a TWEAK_ERR_*. */

#define PAGE TWEAK_PAGE_SIZE

#define EPERM 1
#define ENOENT 2
#define EIO 5
#define EBADF 9
#define EAGAIN 11
#define ENOMEM 12
#define EACCES 13
#define EFAULT 14
#define ENOTBLK 15
#define EEXIST 17
#define ENODEV 19
#define ENOTDIR 20
#define EINVAL 22
#define EMFILE 24
#define ENOTTY 25
#define ESPIPE 29
#define EROFS 30
#define ERANGE 34
#define ENAMETOOLONG 36
#define ENOSYS 38
#define ENOTEMPTY 39

#define LFD_MAX 32
enum { LFD_NONE = 0, LFD_CON = 1, LFD_NULL = 2, LFD_ZERO = 3, LFD_FILE = 4 };

#define O_ACCMODE 3u
#define O_WRONLY 1u
#define O_RDWR 2u
#define O_CREAT 0100u
#define O_TRUNC 01000u
#define O_DIRECTORY 0200000u
#define O_CLOEXEC 02000000u

#define MAP_SHARED 0x01u
#define MAP_PRIVATE 0x02u
#define MAP_FIXED 0x10u
#define MAP_ANONYMOUS 0x20u
/* Hint bits musl and busybox set and that do not change the mapping. */
#define MAP_HINTS (0x40u | 0x800u | 0x1000u | 0x4000u | 0x8000u | 0x20000u | 0x100000u)

#define AT_FDCWD (-100)
#define AT_SYMLINK_NOFOLLOW 0x100
#define AT_EMPTY_PATH 0x1000

#define ARCH_SET_GS 0x1001u
#define ARCH_SET_FS 0x1002u
#define ARCH_GET_FS 0x1003u
#define ARCH_GET_GS 0x1004u

typedef struct {
    u8 kind;
    u8 cloexec;
    u64 pos;
    KFile *file;
} Lfd;

typedef struct {
    u64 brk_base;
    u64 brk;
    u64 tid_addr;
    Lfd fd[LFD_MAX];
} Lproc;

static Lproc g_lin[PROC_CAP];
static u16 g_nosys_seen[24];
static u32 g_nosys_n;

typedef struct {
    u64 dev, ino, nlink;
    u32 mode, uid, gid, pad0;
    u64 rdev;
    i64 size, blksize, blocks;
    i64 atime, atime_nsec, mtime, mtime_nsec, ctime, ctime_nsec;
    i64 unused[3];
} LinuxStat;
_Static_assert(sizeof(LinuxStat) == 144, "Linux struct stat");
_Static_assert(__builtin_offsetof(LinuxStat, mode) == 24, "stat.mode");
_Static_assert(__builtin_offsetof(LinuxStat, size) == 48, "stat.size");
_Static_assert(__builtin_offsetof(LinuxStat, atime) == 72, "stat.atime");

typedef struct {
    u64 base, len;
} LinuxIov;
typedef struct {
    i64 sec, nsec;
} LinuxTs;
typedef struct {
    u16 row, col, xpixel, ypixel;
} LinuxWinsize;
typedef struct {
    char sysname[65], nodename[65], release[65], version[65], machine[65], domainname[65];
} LinuxUts;
_Static_assert(sizeof(LinuxUts) == 390, "Linux utsname");

static Lproc *lin_of(Process *p) {
    int s = proc_index(p);
    if (!p || s < 0 || s >= PROC_CAP || p->personality != PROC_PERSONALITY_LINUX) {
        return 0;
    }
    return &g_lin[s];
}

static i64 terr(int rc) {
    if (rc >= 0) {
        return rc;
    }
    switch (-rc) {
    case TWEAK_ERR_FAULT:
        return -EFAULT;
    case TWEAK_ERR_NOMEM:
        return -ENOMEM;
    case TWEAK_ERR_NOENT:
        return -ENOENT;
    case TWEAK_ERR_PERM:
        return -EACCES;
    case TWEAK_ERR_NOSPC:
        return -ENOMEM;
    case TWEAK_ERR_EXIST:
        return -EEXIST;
    case TWEAK_ERR_IO:
        return -EIO;
    case TWEAK_ERR_NOTSUP:
        return -ENOSYS;
    case TWEAK_ERR_AGAIN:
        return -EAGAIN;
    case TWEAK_ERR_NOTEMPTY:
        return -ENOTEMPTY;
    default:
        return -EINVAL;
    }
}

static int user_cstr(Process *p, u64 ptr, char *dst, u64 cap) {
    if (cap < 2) {
        return -EINVAL;
    }
    for (u64 i = 0; i + 1 < cap; i++) {
        char c = 0;
        if (copy_from_user(p->cr3, &c, ptr + i, 1)) {
            return -EFAULT;
        }
        dst[i] = c;
        if (c == 0) {
            return 0;
        }
    }
    return -ENAMETOOLONG;
}

static int put_user(Process *p, u64 ptr, const void *src, u64 n) {
    if (n == 0) {
        return 0;
    }
    return copy_to_user(p->cr3, ptr, src, n) ? -EFAULT : 0;
}

static int get_user(Process *p, void *dst, u64 ptr, u64 n) {
    if (n == 0) {
        return 0;
    }
    return copy_from_user(p->cr3, dst, ptr, n) ? -EFAULT : 0;
}

void linux_proc_cleanup(Process *p) {
    Lproc *lp = lin_of(p);
    if (!lp) {
        return;
    }
    for (int i = 0; i < LFD_MAX; i++) {
        if (lp->fd[i].kind == LFD_FILE && lp->fd[i].file) {
            kobj_unref(&lp->fd[i].file->obj);
        }
    }
    tweak_memset(lp, 0, sizeof(*lp));
    p->personality = PROC_PERSONALITY_NATIVE;
}

static const char *skip_slash(const char *s) {
    while (*s == '/') {
        s++;
    }
    return s;
}

static int prefix(const char *s, const char *pre) {
    while (*pre) {
        if (*s++ != *pre++) {
            return 0;
        }
    }
    return 1;
}

static int alloc_fd(Lproc *lp) {
    for (int i = 0; i < LFD_MAX; i++) {
        if (lp->fd[i].kind == LFD_NONE) {
            return i;
        }
    }
    return -1;
}

static Lfd *fd_get(Lproc *lp, i64 n) {
    if (n < 0 || n >= LFD_MAX || lp->fd[n].kind == LFD_NONE) {
        return 0;
    }
    return &lp->fd[n];
}

static void fill_stat(LinuxStat *st, u32 mode, u64 ino, i64 size) {
    tweak_memset(st, 0, sizeof(*st));
    st->dev = (mode & 0170000) == 0020000 ? 5 : 1;
    st->ino = ino ? ino : 1;
    st->nlink = 1;
    st->mode = mode;
    st->rdev = st->dev;
    st->size = size;
    st->blksize = 4096;
    st->blocks = (size + 511) / 512;
    u64 sec = clock_now();
    st->mtime = st->atime = st->ctime = (i64)sec;
}

static void close_fd(Lproc *lp, int slot) {
    Lfd *f = &lp->fd[slot];
    if (f->kind == LFD_FILE && f->file) {
        kobj_unref(&f->file->obj);
    }
    tweak_memset(f, 0, sizeof(*f));
}

static i64 fstat_of(Lfd *f, LinuxStat *st) {
    if (f->kind == LFD_FILE && f->file) {
        fill_stat(st, 0100644, (u64)(uptr)f->file, (i64)f->file->size);
        return 0;
    }
    if (f->kind == LFD_NULL || f->kind == LFD_ZERO || f->kind == LFD_CON) {
        fill_stat(st, 0020666, (u64)f->kind, 0);
        return 0;
    }
    return -EBADF;
}

static KFile *open_on_volumes(const char *path, int *err) {
    u64 len = tweak_strlen(path);
    int last = -TWEAK_ERR_NOENT;
    for (int pass = 0; pass < 2; pass++) {
        for (u32 v = 0; v < volume_count(); v++) {
            Volume *vol = volume_get(v);
            if (!vol || (vol->kind == VOL_TFS) != (pass == 0)) {
                continue;
            }
            int e = 0;
            KFile *f = file_open_volume(v, path, len, 0, &e);
            if (f) {
                *err = 0;
                return f;
            }
            if (e) {
                last = e;
            }
        }
    }
    *err = last;
    return 0;
}

static i64 linux_open(Lproc *lp, const char *path, u32 flags) {
    u32 acc = flags & O_ACCMODE;
    if (acc == 3) {
        return -EINVAL;
    }
    if ((flags & (O_CREAT | O_TRUNC)) || acc == O_WRONLY || acc == O_RDWR) {
        return -EROFS; /* milestone 1 is read-only; keeps the test disk unchanged */
    }
    if (flags & O_DIRECTORY) {
        return -ENOTDIR;
    }
    const char *s = skip_slash(path);
    int kind = 0;
    if (tweak_strcmp(s, "dev/null") == 0) {
        kind = LFD_NULL;
    } else if (tweak_strcmp(s, "dev/zero") == 0) {
        kind = LFD_ZERO;
    } else if (tweak_strcmp(s, "dev/console") == 0 || tweak_strcmp(s, "dev/tty") == 0) {
        kind = LFD_CON;
    } else if (prefix(s, "proc/") || prefix(s, "sys/") || prefix(s, "etc/") || tweak_strcmp(s, "proc") == 0 ||
               tweak_strcmp(s, "sys") == 0 || tweak_strcmp(s, "etc") == 0) {
        return -ENOENT;
    }
    int slot = alloc_fd(lp);
    if (slot < 0) {
        return -EMFILE;
    }
    Lfd *f = &lp->fd[slot];
    tweak_memset(f, 0, sizeof(*f));
    f->cloexec = (flags & O_CLOEXEC) ? 1 : 0;
    if (kind) {
        f->kind = (u8)kind;
        return slot;
    }
    int err = 0;
    KFile *file = open_on_volumes(path, &err);
    if (!file) {
        return terr(err);
    }
    f->kind = LFD_FILE;
    f->file = file;
    return slot;
}

static i64 linux_read(Process *p, Lfd *f, u64 buf, u64 count) {
    if (count == 0) {
        return 0;
    }
    if (count > (1u << 20)) {
        count = 1u << 20;
    }
    if (f->kind == LFD_NULL || f->kind == LFD_CON) {
        return 0; /* no tty input in milestone 1: a read is EOF, never a block */
    }
    u8 tmp[1024];
    u64 done = 0;
    while (done < count) {
        u64 n = count - done;
        if (n > sizeof(tmp)) {
            n = sizeof(tmp);
        }
        if (f->kind == LFD_ZERO) {
            tweak_memset(tmp, 0, n);
        } else if (f->kind == LFD_FILE && f->file) {
            i64 got = file_read_kernel(f->file, f->pos, tmp, n);
            if (got < 0) {
                return done ? (i64)done : terr((int)got);
            }
            if (got == 0) {
                break;
            }
            n = (u64)got;
            f->pos += n;
        } else {
            return -EBADF;
        }
        if (put_user(p, buf + done, tmp, n)) {
            return done ? (i64)done : -EFAULT;
        }
        done += n;
        if (f->kind == LFD_FILE) {
            break; /* one kernel read is enough; short reads are legal */
        }
    }
    return (i64)done;
}

static i64 linux_write(Process *p, Lfd *f, u64 buf, u64 count) {
    if (count == 0) {
        return 0;
    }
    if (count > (1u << 20)) {
        count = 1u << 20;
    }
    if (f->kind == LFD_NULL || f->kind == LFD_ZERO) {
        return (i64)count;
    }
    if (f->kind == LFD_FILE) {
        return -EROFS;
    }
    if (f->kind != LFD_CON) {
        return -EBADF;
    }
    u8 tmp[1024];
    u64 done = 0;
    while (done < count) {
        u64 n = count - done;
        if (n > sizeof(tmp)) {
            n = sizeof(tmp);
        }
        if (get_user(p, tmp, buf + done, n)) {
            return done ? (i64)done : -EFAULT;
        }
        console_write((const char *)tmp, n);
        done += n;
    }
    return (i64)done;
}

static i64 map_private(Process *p, u64 addr, u64 size, u32 prot, int fixed, int replace) {
    if (size == 0 || (size & (PAGE - 1)) || (fixed && (addr & (PAGE - 1)))) {
        return -EINVAL;
    }
    if (fixed) {
        if (addr < TWEAK_VM_MIN || size > TWEAK_VM_LIMIT - addr) {
            return -ENOMEM;
        }
        if (replace) {
            int ur = vm_unmap_span(&p->vm, addr, size);
            if (ur == -TWEAK_ERR_INVAL) {
                return -EINVAL;
            }
            if (ur) {
                return terr(ur);
            }
        }
    }
    u64 at = 0;
    int rc = vm_reserve(&p->vm, fixed ? addr : 0, size, prot, 0, &at);
    if (rc) {
        return terr(rc);
    }
    for (u64 off = 0; off < size;) {
        u64 n = size - off;
        if (n > TWEAK_VM_COMMIT_MAX) {
            n = TWEAK_VM_COMMIT_MAX;
        }
        rc = vm_commit(&p->vm, at + off, n, prot);
        if (rc) {
            vm_release(&p->vm, at);
            return terr(rc);
        }
        off += n;
    }
    return (i64)at;
}

static u32 tweak_prot(u32 lprot) {
    u32 prot = 0;
    if (lprot & 1) {
        prot |= TWEAK_PROT_READ;
    }
    if (lprot & 2) {
        prot |= TWEAK_PROT_WRITE;
    }
    if (lprot & 4) {
        prot |= TWEAK_PROT_EXEC;
    }
    return prot;
}

static i64 sys_mmap(Process *p, u64 addr, u64 len, u64 prot, u64 flags, u64 offset) {
    u32 fl = (u32)flags;
    u32 rest = fl & ~MAP_HINTS;
    if (len == 0 || (rest & MAP_SHARED) || (rest & MAP_PRIVATE) == 0) {
        return -EINVAL;
    }
    if ((rest & MAP_ANONYMOUS) == 0) {
        return -ENOSYS; /* file-backed mmap is a later milestone */
    }
    if (rest & ~(MAP_PRIVATE | MAP_FIXED | MAP_ANONYMOUS)) {
        return -EINVAL;
    }
    if (offset != 0) {
        return -EINVAL;
    }
    if (prot & ~7u) {
        return -EINVAL;
    }
    u32 tp = tweak_prot((u32)prot);
    if ((tp & TWEAK_PROT_WRITE) && (tp & TWEAK_PROT_EXEC)) {
        return -EINVAL; /* W^X holds for Linux processes too */
    }
    u64 size = (len + PAGE - 1) & ~(PAGE - 1);
    if (size < len || size > TWEAK_VM_RESERVE_MAX) {
        return -ENOMEM;
    }
    int fixed = (rest & MAP_FIXED) != 0;
    if (fixed && (addr & (PAGE - 1))) {
        return -EINVAL;
    }
    return map_private(p, addr, size, tp, fixed, 1);
}

static i64 sys_brk(Process *p, Lproc *lp, u64 addr) {
    if (addr == 0 || addr < lp->brk_base) {
        return (i64)lp->brk;
    }
    u64 old = lp->brk;
    u64 old_page = (old + PAGE - 1) & ~(PAGE - 1);
    u64 new_page = (addr + PAGE - 1) & ~(PAGE - 1);
    if (new_page > old_page) {
        i64 m = map_private(p, old_page, new_page - old_page, TWEAK_PROT_READ | TWEAK_PROT_WRITE, 1, 0);
        if (m < 0) {
            return (i64)old;
        }
    } else if (new_page < old_page) {
        if (vm_unmap_span(&p->vm, new_page, old_page - new_page)) {
            return (i64)old;
        }
    }
    lp->brk = addr;
    return (i64)addr;
}

static void clock_parts(int mono, i64 *sec, i64 *nsec) {
    u64 ns = (u64)timer_ticks() * (1000000000ull / 100ull);
    if (!mono) {
        u64 wall = clock_now_ns();
        ns = wall ? wall : 1700000000ull * 1000000000ull + ns;
    }
    *sec = (i64)(ns / 1000000000ull);
    *nsec = (i64)(ns % 1000000000ull);
}

static i64 sys_clock(Process *p, u64 which, u64 ptr) {
    if (which > 7) {
        return -EINVAL;
    }
    LinuxTs ts;
    clock_parts(which != 0 && which != 5, &ts.sec, &ts.nsec);
    return put_user(p, ptr, &ts, sizeof(ts)) ? -EFAULT : 0;
}

static void note_nosys(u64 num) {
    if (num > 65535) {
        return;
    }
    for (u32 i = 0; i < g_nosys_n; i++) {
        if (g_nosys_seen[i] == (u16)num) {
            return;
        }
    }
    if (g_nosys_n < 24) {
        g_nosys_seen[g_nosys_n++] = (u16)num;
        klog("linux: nosys %u\n", (unsigned)num);
    }
}

static i64 linux_call(Thread *t, Process *p, u64 num, u64 a0, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5) {
    Lproc *lp = lin_of(p);
    if (!lp) {
        return -ENOSYS;
    }
    (void)a4;
    (void)a5;
    switch (num) {
    case 0: { /* read */
        Lfd *f = fd_get(lp, (i64)a0);
        return f ? linux_read(p, f, a1, a2) : -EBADF;
    }
    case 1: { /* write */
        Lfd *f = fd_get(lp, (i64)a0);
        return f ? linux_write(p, f, a1, a2) : -EBADF;
    }
    case 2: { /* open */
        char path[256];
        int c = user_cstr(p, a0, path, sizeof(path));
        return c ? c : linux_open(lp, path, (u32)a1);
    }
    case 3: { /* close */
        if (!fd_get(lp, (i64)a0)) {
            return -EBADF;
        }
        close_fd(lp, (int)a0);
        return 0;
    }
    case 4:    /* stat */
    case 6: {  /* lstat: no symlinks in milestone 1 */
        char path[256];
        int c = user_cstr(p, a0, path, sizeof(path));
        if (c) {
            return c;
        }
        i64 fd = linux_open(lp, path, 0);
        if (fd < 0) {
            return fd;
        }
        LinuxStat st;
        i64 rc = fstat_of(&lp->fd[fd], &st);
        close_fd(lp, (int)fd);
        if (rc) {
            return rc;
        }
        return put_user(p, a1, &st, sizeof(st));
    }
    case 5: { /* fstat */
        Lfd *f = fd_get(lp, (i64)a0);
        if (!f) {
            return -EBADF;
        }
        LinuxStat st;
        i64 rc = fstat_of(f, &st);
        return rc ? rc : put_user(p, a1, &st, sizeof(st));
    }
    case 8: { /* lseek */
        Lfd *f = fd_get(lp, (i64)a0);
        if (!f) {
            return -EBADF;
        }
        if (f->kind != LFD_FILE || !f->file) {
            return -ESPIPE;
        }
        i64 off = (i64)a1;
        i64 base = a2 == 0 ? 0 : a2 == 1 ? (i64)f->pos : a2 == 2 ? (i64)f->file->size : -1;
        if (base < 0) {
            return -EINVAL;
        }
        if (off > 0 && base > (i64)((u64)~0ULL >> 1) - off) {
            return -EINVAL;
        }
        if (base + off < 0) {
            return -EINVAL;
        }
        f->pos = (u64)(base + off);
        return base + off;
    }
    case 9:
        return sys_mmap(p, a0, a1, a2, a3, a5);
    case 10: { /* mprotect */
        if (a0 & (PAGE - 1) || a1 == 0) {
            return -EINVAL;
        }
        if (a2 & ~7u) {
            return -EINVAL;
        }
        u32 tp = tweak_prot((u32)a2);
        if ((tp & TWEAK_PROT_WRITE) && (tp & TWEAK_PROT_EXEC)) {
            return -EINVAL;
        }
        u64 size = (a1 + PAGE - 1) & ~(PAGE - 1);
        int rc = vm_protect(&p->vm, a0, size, tp, 0);
        if (rc == -TWEAK_ERR_FAULT) {
            return -ENOMEM;
        }
        return rc ? terr(rc) : 0;
    }
    case 11: { /* munmap */
        if (a0 & (PAGE - 1) || a1 == 0) {
            return -EINVAL;
        }
        u64 size = (a1 + PAGE - 1) & ~(PAGE - 1);
        int rc = vm_unmap_span(&p->vm, a0, size);
        return rc == -TWEAK_ERR_INVAL ? -EINVAL : rc ? terr(rc) : 0;
    }
    case 12:
        return sys_brk(p, lp, a0);
    case 13: /* rt_sigaction: recorded as success, never delivered */
    case 14: /* rt_sigprocmask */
        if (a3 != 8) {
            return -EINVAL;
        }
        if (num == 14 && a2) {
            u64 z = 0;
            int c = put_user(p, a2, &z, 8);
            if (c) {
                return c;
            }
        }
        return 0;
    case 16: { /* ioctl */
        Lfd *f = fd_get(lp, (i64)a0);
        if (!f) {
            return -EBADF;
        }
        if (f->kind != LFD_CON) {
            return -ENOTTY;
        }
        if (a1 == 0x5413) { /* TIOCGWINSZ */
            LinuxWinsize w = {25, 80, 0, 0};
            return put_user(p, a2, &w, sizeof(w));
        }
        if (a1 == 0x5401 || a1 == 0x5402 || a1 == 0x5403 || a1 == 0x5404) {
            return 0; /* TCGETS/TCSETS: no line discipline yet */
        }
        return -ENOTTY;
    }
    case 19: /* readv */
    case 20: { /* writev */
        Lfd *f = fd_get(lp, (i64)a0);
        if (!f) {
            return -EBADF;
        }
        if (a2 > 1024) {
            return -EINVAL;
        }
        i64 total = 0;
        for (u64 i = 0; i < a2; i++) {
            LinuxIov iov;
            if (get_user(p, &iov, a1 + i * sizeof(iov), sizeof(iov))) {
                return total ? total : -EFAULT;
            }
            i64 n = num == 20 ? linux_write(p, f, iov.base, iov.len) : linux_read(p, f, iov.base, iov.len);
            if (n < 0) {
                return total ? total : n;
            }
            total += n;
            if ((u64)n < iov.len) {
                break;
            }
        }
        return total;
    }
    case 21: { /* access */
        char path[256];
        int c = user_cstr(p, a0, path, sizeof(path));
        if (c) {
            return c;
        }
        i64 fd = linux_open(lp, path, 0);
        if (fd < 0) {
            return fd;
        }
        close_fd(lp, (int)fd);
        return 0;
    }
    case 24: /* sched_yield, handled by the caller */
        return 0;
    case 28: /* madvise: ignored */
        return 0;
    case 32: /* dup */
    case 33: /* dup2 */
    case 292: { /* dup3 */
        Lfd *f = fd_get(lp, (i64)a0);
        if (!f) {
            return -EBADF;
        }
        int slot;
        if (a0 == a1 && num == 292) {
            return -EINVAL; /* dup3 rejects a duplicate of the same descriptor */
        }
        if (a0 == a1 && num == 33) {
            return (i64)a0;
        }
        if (num == 32) {
            slot = alloc_fd(lp);
            if (slot < 0) {
                return -EMFILE;
            }
        } else {
            if ((i64)a1 < 0 || a1 >= LFD_MAX || (num == 292 && a0 == a1)) {
                return -EINVAL;
            }
            close_fd(lp, (int)a1);
            slot = (int)a1;
        }
        lp->fd[slot] = *f;
        lp->fd[slot].cloexec = (num == 292 && (a2 & O_CLOEXEC)) ? 1 : 0;
        if (f->kind == LFD_FILE && f->file && kobj_ref(&f->file->obj)) {
            tweak_memset(&lp->fd[slot], 0, sizeof(lp->fd[slot]));
            return -ENOMEM;
        }
        return slot;
    }
    case 39: /* getpid */
    case 186: /* gettid: the main thread's Linux id is the process id */
        return (i64)p->pid;
    case 63: { /* uname */
        LinuxUts u;
        tweak_memset(&u, 0, sizeof(u));
        tweak_strcpy(u.sysname, "Linux", sizeof(u.sysname));
        tweak_strcpy(u.nodename, "tweak", sizeof(u.nodename));
        tweak_strcpy(u.release, "6.1.0-tweak", sizeof(u.release));
        tweak_strcpy(u.version, "TweakKernel Linux personality", sizeof(u.version));
        tweak_strcpy(u.machine, "x86_64", sizeof(u.machine));
        tweak_strcpy(u.domainname, "(none)", sizeof(u.domainname));
        return put_user(p, a0, &u, sizeof(u));
    }
    case 72: { /* fcntl */
        Lfd *f = fd_get(lp, (i64)a0);
        if (!f) {
            return -EBADF;
        }
        if (a1 == 1) { /* F_GETFD */
            return f->cloexec ? 1 : 0;
        }
        if (a1 == 2) { /* F_SETFD */
            f->cloexec = (a2 & 1) ? 1 : 0;
            return 0;
        }
        if (a1 == 3) { /* F_GETFL */
            return f->kind == LFD_FILE ? 0 : (i64)O_RDWR;
        }
        if (a1 == 4) { /* F_SETFL */
            return 0;
        }
        return -EINVAL;
    }
    case 79: { /* getcwd */
        if (a1 < 2) {
            return -ERANGE;
        }
        return put_user(p, a0, "/", 2) ? -EFAULT : (i64)a0;
    }
    case 89: /* readlink */
        return -ENOENT;
    case 96: { /* gettimeofday */
        LinuxTs ts;
        clock_parts(0, &ts.sec, &ts.nsec);
        i64 usec = ts.nsec / 1000;
        i64 tv[2] = {ts.sec, usec};
        return put_user(p, a0, tv, sizeof(tv));
    }
    case 102: /* getuid */
    case 104: /* getgid */
    case 107: /* geteuid */
    case 108: /* getegid */
    case 110: /* getppid */
        return 0;
    case 157: { /* prctl */
        if (a0 == 15) { /* PR_SET_NAME */
            return 0;
        }
        if (a0 == 16) { /* PR_GET_NAME */
            char name[16];
            tweak_memset(name, 0, sizeof(name));
            tweak_strcpy(name, p->name, sizeof(name));
            return put_user(p, a1, name, sizeof(name));
        }
        return -EINVAL;
    }
    case 158: { /* arch_prctl */
        if (a0 == ARCH_SET_FS || a0 == ARCH_SET_GS) {
            if (a1 >= TWEAK_USER_LIMIT) {
                return -EINVAL;
            }
            thread_set_tls(t, a0 == ARCH_SET_FS ? TWEAK_TLS_FS : TWEAK_TLS_GS, a1);
            return 0;
        }
        if (a0 == ARCH_GET_FS || a0 == ARCH_GET_GS) {
            thread_sync_tls(t);
            u64 v = a0 == ARCH_GET_FS ? t->fs_base : t->gs_base;
            return put_user(p, a1, &v, 8);
        }
        return -EINVAL;
    }
    case 201: { /* time */
        i64 sec = 0, nsec = 0;
        clock_parts(0, &sec, &nsec);
        if (a0 && put_user(p, a0, &sec, 8)) {
            return -EFAULT;
        }
        return sec;
    }
    case 218: /* set_tid_address */
        lp->tid_addr = a0;
        return (i64)p->pid;
    case 228:
        return sys_clock(p, a0, a1);
    case 257: { /* openat */
        if ((i64)a0 != AT_FDCWD) {
            return -ENOTDIR; /* no directory fds yet */
        }
        char path[256];
        int c = user_cstr(p, a1, path, sizeof(path));
        return c ? c : linux_open(lp, path, (u32)a2);
    }
    case 262: { /* newfstatat */
        if ((a3 & AT_EMPTY_PATH) && a1) {
            char first = 0;
            if (copy_from_user(p->cr3, &first, a1, 1)) {
                return -EFAULT;
            }
            if (first == 0) {
                Lfd *f = fd_get(lp, (i64)a0);
                if (!f) {
                    return -EBADF;
                }
                LinuxStat st;
                i64 rc = fstat_of(f, &st);
                return rc ? rc : put_user(p, a2, &st, sizeof(st));
            }
        }
        if ((i64)a0 != AT_FDCWD) {
            return -ENOTDIR;
        }
        (void)AT_SYMLINK_NOFOLLOW;
        char path[256];
        int c = user_cstr(p, a1, path, sizeof(path));
        if (c) {
            return c;
        }
        i64 fd = linux_open(lp, path, 0);
        if (fd < 0) {
            return fd;
        }
        LinuxStat st;
        i64 rc = fstat_of(&lp->fd[fd], &st);
        close_fd(lp, (int)fd);
        return rc ? rc : put_user(p, a2, &st, sizeof(st));
    }
    case 273: /* set_robust_list: accepted, not acted on */
        return 0;
    case 302: /* prlimit64 */
        if (a0 != 0 && a0 != p->pid) {
            return -EINVAL;
        }
        if (a3) {
            u64 lim[2] = {~(u64)0, ~(u64)0};
            int c = put_user(p, a3, lim, sizeof(lim));
            if (c) {
                return c;
            }
        }
        return 0;
    case 318: { /* getrandom */
        if (a1 > 256) {
            a1 = 256;
        }
        u8 tmp[256];
        u64 x = timer_ticks() ^ 0x6a09e667f3bcc909ULL ^ a0;
        for (u64 i = 0; i < a1; i++) {
            x = x * 6364136223846793005ULL + 1;
            tmp[i] = (u8)(x >> 33);
        }
        return put_user(p, a0, tmp, a1) ? -EFAULT : (i64)a1;
    }
    default:
        note_nosys(num);
        return -ENOSYS;
    }
}

InterruptFrame *linux_syscall(Thread *t, InterruptFrame *frame) {
    Process *p = t->proc;
    u64 num = frame->rax;
    u64 a0 = frame->rdi, a1 = frame->rsi, a2 = frame->rdx;
    u64 a3 = frame->r10, a4 = frame->r8, a5 = frame->r9;
    if (num == 60 || num == 231) { /* exit, exit_group */
        i64 st = (i64)(i32)a0;
        accept_exit_call(p, num, st);
        process_kill(p, st, TWEAK_EXIT_NORMAL, 0);
        accept_check();
        return sched_switch(frame, 0);
    }
    if (num == 24) { /* sched_yield */
        frame->rax = 0;
        return sched_switch(frame, 1);
    }
    frame->rax = (u64)linux_call(t, p, num, a0, a1, a2, a3, a4, a5);
    return frame;
}

int linux_prepare(Process *p, u64 stack, u64 stack_bytes, u64 phdr, u16 phent, u16 phnum, u64 entry,
                  const char *const *argv, u32 argc, u64 *rsp) {
    int slot = proc_index(p);
    if (slot < 0 || !rsp) {
        return -TWEAK_ERR_INVAL;
    }
    Lproc *lp = &g_lin[slot];
    tweak_memset(lp, 0, sizeof(*lp));
    p->personality = PROC_PERSONALITY_LINUX;
    lp->brk_base = (p->image_base + p->image_size + (PAGE - 1)) & ~(PAGE - 1);
    lp->brk = lp->brk_base;
    lp->fd[0].kind = LFD_CON;
    lp->fd[1].kind = LFD_CON;
    lp->fd[2].kind = LFD_CON;

    const char *av[8];
    u32 nac = argc;
    if (nac == 0 || !argv) {
        av[0] = p->name[0] ? p->name : "linux";
        nac = 1;
    } else {
        if (nac > 8) {
            nac = 8;
        }
        for (u32 i = 0; i < nac; i++) {
            av[i] = argv[i] ? argv[i] : "";
        }
    }
    u8 strs[1024];
    u32 sl = 0;
    u32 off[8];
    for (u32 i = 0; i < nac; i++) {
        off[i] = sl;
        u32 n = 0;
        while (av[i][n]) {
            n++;
        }
        if (sl + n + 1 >= sizeof(strs)) {
            p->personality = PROC_PERSONALITY_NATIVE;
            return -TWEAK_ERR_INVAL;
        }
        tweak_memcpy(strs + sl, av[i], n);
        strs[sl + n] = 0;
        sl += n + 1;
    }
    u32 rnd = sl;
    if (sl + 16 > sizeof(strs)) {
        p->personality = PROC_PERSONALITY_NATIVE;
        return -TWEAK_ERR_INVAL;
    }
    for (u32 i = 0; i < 16; i++) {
        strs[sl++] = (u8)(0xA5u ^ (i * 17u));
    }

    u64 vec[48];
    u32 n = 0;
    vec[n++] = nac;
    /* Filled with real addresses once dest is known. Placeholders are offsets. */
    u32 argv_at = n;
    for (u32 i = 0; i < nac; i++) {
        vec[n++] = off[i];
    }
    vec[n++] = 0;
    vec[n++] = 0; /* empty environment */
    u32 aux_at = n;
    /* type, value. Pointer values are string offsets until relocated. */
    static const u64 aux_t[] = {3, 4, 5, 6, 7, 9, 11, 12, 13, 14, 16, 17, 23, 25, 31, 0};
    u64 aux_v[16];
    aux_v[0] = phdr;
    aux_v[1] = phent;
    aux_v[2] = phnum;
    aux_v[3] = 4096;
    aux_v[4] = 0;
    aux_v[5] = entry;
    aux_v[6] = 0;
    aux_v[7] = 0;
    aux_v[8] = 0;
    aux_v[9] = 0;
    aux_v[10] = 0x07008131ULL; /* FPU TSC MSR CX8 CMOV FXSR SSE SSE2 */
    aux_v[11] = 100;
    aux_v[12] = 0;
    aux_v[13] = rnd; /* relocated */
    aux_v[14] = off[0];
    aux_v[15] = 0;
    for (u32 i = 0; i < 16; i++) {
        vec[n++] = aux_t[i];
        vec[n++] = aux_v[i];
    }
    u32 vb = n * 8;
    u32 total = vb + sl;
    if (n > 48 || total + 4096 > stack_bytes || stack + stack_bytes < stack) {
        p->personality = PROC_PERSONALITY_NATIVE;
        return -TWEAK_ERR_NOMEM;
    }
    u64 dest = (stack + stack_bytes - total) & ~15ULL;
    if (dest < stack + 4096) {
        p->personality = PROC_PERSONALITY_NATIVE;
        return -TWEAK_ERR_NOMEM;
    }
    u64 str_base = dest + vb;
    for (u32 i = 0; i < nac; i++) {
        vec[argv_at + i] = str_base + off[i];
    }
    vec[aux_at + 13 * 2 + 1] = str_base + rnd; /* AT_RANDOM value */
    vec[aux_at + 14 * 2 + 1] = str_base + off[0]; /* AT_EXECFN value */
    u8 image[2048];
    if (vb + sl > sizeof(image)) {
        p->personality = PROC_PERSONALITY_NATIVE;
        return -TWEAK_ERR_NOMEM;
    }
    tweak_memset(image, 0, vb + sl);
    tweak_memcpy(image, vec, vb);
    tweak_memcpy(image + vb, strs, sl);
    if (proc_user_write(p, dest, image, vb + sl)) {
        p->personality = PROC_PERSONALITY_NATIVE;
        return -TWEAK_ERR_FAULT;
    }
    *rsp = dest;
    return 0;
}

static int spawn_linux(const char *path, const char *name, const char *const *argv, u32 argc) {
    int err = 0;
    KFile *f = open_on_volumes(path, &err);
    if (!f) {
        return 1; /* not installed: the demo set is optional */
    }
    Process *p = proc_create_elf_args(name, f, argv, argc, &err);
    kobj_unref(&f->obj);
    if (!p) {
        klog("linux: %s did not start (%d)\n", name, err);
        return -1;
    }
    klog("linux: start name=%s pid=%u\n", p->name, (unsigned)p->pid);
    return 0;
}

void linux_launch_demos(void) {
    static const char *hello[] = {"linux-hello"};
    static const char *basics[] = {"linux-basics"};
    static const char *echo[] = {"busybox", "echo", "LINUX_BUSYBOX_OK"};
    static const char *cat[] = {"busybox", "cat", "/TweakOS/System/linux-msg.txt"};
    spawn_linux("TweakOS/System/linux-hello", "linux-hello", hello, 1);
    spawn_linux("TweakOS/System/linux-basics", "linux-basics", basics, 1);
    spawn_linux("TweakOS/System/linux-busybox", "linux-echo", echo, 3);
    spawn_linux("TweakOS/System/linux-busybox", "linux-cat", cat, 3);
}

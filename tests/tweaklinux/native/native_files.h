#ifndef TWEAKLINUX_NATIVE_FILES_H
#define TWEAKLINUX_NATIVE_FILES_H

/* Linux x86-64 guest numbers; all host operations use TweakKernel ABI 2. */
#define TL_LINUX_READ   0ull
#define TL_LINUX_OPEN   2ull
#define TL_LINUX_CLOSE  3ull
#define TL_LINUX_LSEEK  8ull
#define TL_LINUX_FSTAT  5ull
#define TL_LINUX_OPENAT 257ull
#define TL_GUEST_FD_COUNT 32u
#define TL_AT_FDCWD (-100)

struct tl_guest_file {
    int64_t handle;        /* Native TweakKernel handle (never exposed to guest). */
    uint64_t offset;       /* Linux file description's byte offset. */
    uint64_t size;         /* Size as reported by TweakKernel FILE_QUERY. */
    uint64_t id;           /* FS_STAT stable file id, if available. */
    uint64_t mtime;        /* FS_STAT mtime in seconds, if available. */
    int active;
};
static struct tl_guest_file tl_guest_files[TL_GUEST_FD_COUNT];
static uint32_t tl_root_volume;
static int64_t tl_stdin_handle;

static int64_t tl_linux_error(int64_t value) {
    if (value >= 0) return value;
    switch (-value) {
    case TWEAK_ERR_NOSYS: return -38;    /* ENOSYS */
    case TWEAK_ERR_FAULT: return -14;    /* EFAULT */
    case TWEAK_ERR_INVAL: return -22;    /* EINVAL */
    case TWEAK_ERR_NOMEM: return -12;    /* ENOMEM */
    case TWEAK_ERR_BADH: return -9;      /* EBADF */
    case TWEAK_ERR_PERM: return -13;     /* EACCES */
    case TWEAK_ERR_AGAIN: return -11;    /* EAGAIN */
    case TWEAK_ERR_STATE: return -16;    /* EBUSY */
    case TWEAK_ERR_NOENT: return -2;     /* ENOENT */
    case TWEAK_ERR_NOTSUP: return -95;   /* EOPNOTSUPP */
    case TWEAK_ERR_IO: return -5;        /* EIO */
    case TWEAK_ERR_EXIST: return -17;    /* EEXIST */
    case TWEAK_ERR_NOSPC: return -28;    /* ENOSPC */
    case TWEAK_ERR_NOTEMPTY: return -39; /* ENOTEMPTY */
    default: return -5;
    }
}

/* M2 supports read-only TweakFS files. Relative paths start at the
 * guest root, and only AT_FDCWD is accepted for relative openat().
 * A future VFS layer will implement proper cwd and directory fd semantics.
 *
 * This is NOT a sandbox. Linux guests currently share the runtime address
 * space, so untrusted executables MUST NOT be run here. */
static int64_t tl_linux_openat(int64_t dirfd, const char *pathname, uint64_t flags) {
    if (!pathname) return -14;              /* EFAULT */
    if (flags & 3u) return -30;             /* EROFS: read-only implementation */
    /* Accept only O_RDONLY, O_LARGEFILE and O_CLOEXEC. */
    if (flags & ~(0x8000ull | 0x80000ull)) return -95;
    int absolute = pathname[0] == '/';
    if (!absolute && dirfd != TL_AT_FDCWD) return -9; /* EBADF */
    while (*pathname == '/') ++pathname;
    size_t length = str_len(pathname);
    if (!length) return -2;
    if (length > TWEAK_FS_PATH_MAX) return -36; /* ENAMETOOLONG */
    size_t start = 0;
    for (size_t i = 0; i <= length; ++i) {
        if (pathname[i] == '\\' || pathname[i] == ':') return -13;
        if (pathname[i] == '/' || pathname[i] == '\0') {
            if (i - start == 2 && pathname[start] == '.' && pathname[start + 1] == '.')
                return -13;                    /* deny volume/root traversal */
            start = i + 1;
        }
    }

    uint32_t slot = TL_GUEST_FD_COUNT;
    for (uint32_t i = 3; i < TL_GUEST_FD_COUNT; ++i) {
        if (!tl_guest_files[i].active) { slot = i; break; }
    }
    if (slot == TL_GUEST_FD_COUNT) return -24; /* EMFILE */

    int64_t h = tk6(TWEAK_SYS_FS_OPEN, tl_root_volume, (uint64_t)pathname,
                    length, 0, 0, 0);
    if (h < 0) return tl_linux_error(h);
    TweakFileInfo info = {0};
    int64_t qr = tk3(TWEAK_SYS_FILE_QUERY, (uint64_t)h, (uint64_t)&info, 0);
    if (qr < 0) {
        (void)tk3(TWEAK_SYS_CLOSE, (uint64_t)h, 0, 0);
        return tl_linux_error(qr);
    }
    TweakStat metadata = {0};
    /* FILE_QUERY is authoritative for the size; FS_STAT supplies optional
     * metadata to emulate the Linux stat structure. */
    int64_t sr = tk6(TWEAK_SYS_FS_STAT, tl_root_volume, (uint64_t)pathname,
                     length, (uint64_t)&metadata, sizeof(metadata), 0);
    tl_guest_files[slot].handle = h;
    tl_guest_files[slot].offset = 0;
    tl_guest_files[slot].size = info.size;
    tl_guest_files[slot].id = sr == 0 ? metadata.id : 0;
    tl_guest_files[slot].mtime = sr == 0 ? metadata.mtime : 0;
    tl_guest_files[slot].active = 1;
    return (int64_t)slot;
}

static int64_t tl_linux_read(uint64_t fd, uint64_t buffer, uint64_t count) {
    if (count > (1ull << 20)) count = (1ull << 20);
    if (!count) return 0;
    if (fd == 0) {
        if (tl_stdin_handle <= 0) return -9;
        return tl_linux_error(tk3(TWEAK_SYS_PIPE_READ, (uint64_t)tl_stdin_handle,
                                  buffer, count));
    }
    if (fd >= TL_GUEST_FD_COUNT || !tl_guest_files[fd].active) return -9;
    struct tl_guest_file *f = &tl_guest_files[fd];
    int64_t n = tk6(TWEAK_SYS_FILE_READ, (uint64_t)f->handle, buffer,
                    count, f->offset, 0, 0);
    if (n < 0) return tl_linux_error(n);
    f->offset += (uint64_t)n;
    return n;
}

static int64_t tl_linux_close(uint64_t fd) {
    if (fd < 3 || fd >= TL_GUEST_FD_COUNT || !tl_guest_files[fd].active) return -9;
    int64_t h = tl_guest_files[fd].handle;
    int64_t rc = tk3(TWEAK_SYS_CLOSE, (uint64_t)h, 0, 0);
    if (rc < 0) return tl_linux_error(rc);
    tl_guest_files[fd].active = 0;
    return 0;
}

static int64_t tl_linux_lseek(uint64_t fd, int64_t delta, uint64_t whence) {
    if (fd < 3 || fd >= TL_GUEST_FD_COUNT || !tl_guest_files[fd].active) return -9;
    struct tl_guest_file *f = &tl_guest_files[fd];
    uint64_t base;
    if (whence == 0) base = 0;
    else if (whence == 1) base = f->offset;
    else if (whence == 2) base = f->size;
    else return -22;
    if (base > INT64_MAX) return -75;       /* EOVERFLOW */
    int64_t result;
    if (__builtin_add_overflow((int64_t)base, delta, &result) || result < 0)
        return -22;
    f->offset = (uint64_t)result;
    return result;
}

/* Linux x86-64 struct stat, syscall ABI (144 bytes), not a native
 * TweakKernel structure. Hard-coded metadata are explicitly synthetic:
 * these files currently expose a read-only regular-file personality. */
struct tl_linux_timespec {
    int64_t tv_sec;
    int64_t tv_nsec;
};
struct tl_linux_stat {
    uint64_t st_dev, st_ino, st_nlink;
    uint32_t st_mode, st_uid, st_gid, __pad0;
    uint64_t st_rdev;
    int64_t st_size, st_blksize, st_blocks;
    struct tl_linux_timespec st_atim, st_mtim, st_ctim;
    int64_t __unused[3];
};
_Static_assert(sizeof(struct tl_linux_stat) == 144, "Linux x86_64 stat ABI");
_Static_assert(offsetof(struct tl_linux_stat, st_size) == 48, "Linux stat size offset");

static int64_t tl_linux_fstat(uint64_t fd, uint64_t output) {
    if (fd < 3 || fd >= TL_GUEST_FD_COUNT || !tl_guest_files[fd].active)
        return -9; /* EBADF */
    if (!output) return -14; /* EFAULT */
    struct tl_guest_file *f = &tl_guest_files[fd];
    if (f->size > INT64_MAX) return -75; /* EOVERFLOW */
    struct tl_linux_stat *st = (struct tl_linux_stat *)(uintptr_t)output;
    zero_bytes((uint8_t *)st, sizeof(*st));
    st->st_dev = tl_root_volume;
    st->st_ino = f->id;
    st->st_nlink = 1;
    st->st_mode = 0100444u; /* S_IFREG | read permissions */
    st->st_size = (int64_t)f->size;
    st->st_blksize = 4096;
    st->st_blocks = (int64_t)((f->size + 511ull) / 512ull);
    st->st_mtim.tv_sec = (int64_t)f->mtime;
    st->st_ctim.tv_sec = (int64_t)f->mtime;
    return 0;
}

#endif

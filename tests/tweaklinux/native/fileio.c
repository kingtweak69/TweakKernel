/* Linux guest read-only file descriptors backed by native TweakKernel files.
 * This is a deliberately limited POSIX personality, not a Linux host shim.
 * Handles and offsets live in TweakLinux; kernel handles are never guest FDs.
 */
#include <stdint.h>
#include <stddef.h>
#include "tweak/syscall.h"
#include "fileio.h"

#define TL_FD_COUNT 64u
#define TL_FD_FIRST 3u
#define TL_PATH_MAX 260u
#define TL_READ_MAX (1024ull * 1024ull)
#define TL_LINUX_AT_FDCWD (-100ll)
#define TL_LINUX_O_CLOEXEC 0x80000ull
#define TL_LINUX_O_LARGEFILE 0x8000ull

typedef struct {
    int64_t handle;
    uint64_t offset;
} GuestFd;

static GuestFd guest_fd[TL_FD_COUNT];
static uint32_t root_volume;

static int64_t tk6(uint64_t number, uint64_t a, uint64_t b, uint64_t c,
                   uint64_t d, uint64_t e, uint64_t f) {
    int64_t result;
    register uint64_t r10 __asm__("r10") = d;
    register uint64_t r8 __asm__("r8") = e;
    register uint64_t r9 __asm__("r9") = f;
    __asm__ volatile("syscall"
                     : "=a"(result)
                     : "a"(number), "D"(a), "S"(b), "d"(c),
                       "r"(r10), "r"(r8), "r"(r9)
                     : "rcx", "r11", "memory");
    return result;
}

static int64_t linux_result(int64_t result) {
    if (result >= 0) return result;
    switch (-result) {
    case TWEAK_ERR_NOSYS: return -38;   /* ENOSYS */
    case TWEAK_ERR_FAULT: return -14;   /* EFAULT */
    case TWEAK_ERR_INVAL: return -22;   /* EINVAL */
    case TWEAK_ERR_NOMEM: return -12;   /* ENOMEM */
    case TWEAK_ERR_BADH: return -9;     /* EBADF */
    case TWEAK_ERR_PERM: return -13;    /* EACCES */
    case TWEAK_ERR_AGAIN: return -11;   /* EAGAIN */
    case TWEAK_ERR_STATE: return -16;   /* EBUSY */
    case TWEAK_ERR_NOENT: return -2;    /* ENOENT */
    case TWEAK_ERR_NOTSUP: return -95;  /* EOPNOTSUPP */
    case TWEAK_ERR_IO: return -5;       /* EIO */
    case TWEAK_ERR_EXIST: return -17;   /* EEXIST */
    case TWEAK_ERR_NOSPC: return -28;   /* ENOSPC */
    case TWEAK_ERR_NOTEMPTY: return -39; /* ENOTEMPTY */
    default: return -5;
    }
}

void tl_fs_init(uint32_t volume) {
    root_volume = volume;
}

/* The initial guest cwd is the root of the selected TweakFS volume.
 * Paths inside the guest are Linux paths, e.g. /TweakOS/System/version.txt.
 * Native FS_OPEN expects no initial '/'. Kernel FS validates components.
 * For this milestone directory handles, chdir, symlinks and writes are not
 * yet emulated. No sandbox/isolation is claimed. */
int64_t tl_fs_openat(int64_t dirfd, uint64_t guest_path, uint64_t flags) {
    if (!guest_path) return -14;
    if (flags & ~(TL_LINUX_O_CLOEXEC | TL_LINUX_O_LARGEFILE))
        return -95; /* Read-only O_RDONLY, optional CLOEXEC/LARGEFILE. */
    if (dirfd != TL_LINUX_AT_FDCWD)
        return -9; /* directory FDs are not implemented yet */
    const char *input = (const char *)(uintptr_t)guest_path;
    char path[TL_PATH_MAX];
    uint32_t n = 0;
    while (*input == '/') ++input;
    while (n < TL_PATH_MAX && input[n]) {
        path[n] = input[n];
        ++n;
    }
    if (n == TL_PATH_MAX) return -36; /* ENAMETOOLONG */
    if (!n) return -21; /* EISDIR */
    int slot = -1;
    for (uint32_t i = TL_FD_FIRST; i < TL_FD_COUNT; ++i) {
        if (!guest_fd[i].handle) { slot = (int)i; break; }
    }
    if (slot < 0) return -24; /* EMFILE */
    int64_t handle = tk6(TWEAK_SYS_FS_OPEN, root_volume,
                         (uint64_t)(uintptr_t)path, n, 0, 0, 0);
    if (handle < 0) return linux_result(handle);
    guest_fd[slot].handle = handle;
    guest_fd[slot].offset = 0;
    return slot;
}

static GuestFd *get_fd(uint64_t fd) {
    if (fd < TL_FD_FIRST || fd >= TL_FD_COUNT) return NULL;
    return guest_fd[fd].handle > 0 ? &guest_fd[fd] : NULL;
}

int64_t tl_fs_pread(uint64_t fd, uint64_t buffer, uint64_t count, int64_t offset) {
    GuestFd *f = get_fd(fd);
    if (!f) return -9;
    if (offset < 0) return -22;
    if (!count) return 0;
    if (!buffer) return -14;
    if (count > TL_READ_MAX) count = TL_READ_MAX;
    return linux_result(tk6(TWEAK_SYS_FILE_READ,
                           (uint64_t)f->handle, buffer, count,
                           (uint64_t)offset, 0, 0));
}

int64_t tl_fs_read(uint64_t fd, uint64_t buffer, uint64_t count) {
    GuestFd *f = get_fd(fd);
    if (!f) return -9;
    int64_t got = tl_fs_pread(fd, buffer, count, (int64_t)f->offset);
    if (got > 0) f->offset += (uint64_t)got;
    return got;
}

int64_t tl_fs_lseek(uint64_t fd, int64_t offset, uint64_t whence) {
    GuestFd *f = get_fd(fd);
    if (!f) return -9;
    uint64_t base = 0;
    if (whence == 1) {
        base = f->offset;
    } else if (whence == 2) {
        TweakFileInfo info = {0};
        int64_t rc = tk6(TWEAK_SYS_FILE_QUERY, (uint64_t)f->handle,
                         (uint64_t)(uintptr_t)&info, 0, 0, 0, 0);
        if (rc < 0) return linux_result(rc);
        base = info.size;
    } else if (whence != 0) {
        return -22;
    }
    uint64_t next;
    if (offset >= 0) {
        if (base > 0x7fffffffffffffffull - (uint64_t)offset)
            return -75; /* EOVERFLOW */
        next = base + (uint64_t)offset;
    } else {
        uint64_t magnitude = 0 - (uint64_t)offset; /* handles INT64_MIN */
        if (base < magnitude) return -22;
        next = base - magnitude;
    }
    f->offset = next;
    return (int64_t)next;
}

int64_t tl_fs_close(uint64_t fd) {
    GuestFd *f = get_fd(fd);
    if (!f) return -9;
    int64_t rc = tk6(TWEAK_SYS_CLOSE, (uint64_t)f->handle,
                     0, 0, 0, 0, 0);
    if (rc < 0) return linux_result(rc);
    f->handle = 0;
    f->offset = 0;
    return 0;
}

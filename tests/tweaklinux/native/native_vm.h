#ifndef TWEAKLINUX_NATIVE_VM_H
#define TWEAKLINUX_NATIVE_VM_H

/* Linux x86-64 guest VM syscalls. Native kernel calls are TWEAK_SYS_* only. */
#define TL_LINUX_MMAP     9ull
#define TL_LINUX_MPROTECT 10ull
#define TL_LINUX_MUNMAP   11ull

#define TL_MAP_SHARED           0x01ull
#define TL_MAP_PRIVATE          0x02ull
#define TL_MAP_FIXED            0x10ull
#define TL_MAP_ANONYMOUS        0x20ull
#define TL_MAP_FIXED_NOREPLACE  0x100000ull
#define TL_GUEST_MAP_COUNT 16u
#define TL_MAP_MAX (16ull * 1024ull * 1024ull)

struct tl_guest_map {
    uint64_t base;
    uint64_t size;
    int active;
};
static struct tl_guest_map tl_guest_maps[TL_GUEST_MAP_COUNT];

static int64_t tl_linux_mmap(uint64_t addr, uint64_t length, uint64_t prot,
                             uint64_t flags, uint64_t fd, uint64_t offset) {
    if (!length || length > TL_MAP_MAX || length > UINT64_MAX - 4095ull)
        return -22; /* EINVAL, native commit is capped at 16 MiB */
    uint64_t size = page_up(length);
    if (size > TL_MAP_MAX || prot & ~7ull || ((prot & 2ull) && (prot & 4ull)))
        return -22; /* EINVAL; TweakKernel enforces W^X */
    /* MAP_FIXED would replace existing native loader/startup allocations.
     * Reject it until a safe guest-only VA manager exists. */
    if ((flags & TL_MAP_PRIVATE) == 0 || (flags & TL_MAP_SHARED) ||
        (flags & TL_MAP_FIXED) ||
        (flags & ~(TL_MAP_PRIVATE | TL_MAP_ANONYMOUS |
                   TL_MAP_FIXED_NOREPLACE)))
        return -95; /* EOPNOTSUPP */
    const int anonymous = (flags & TL_MAP_ANONYMOUS) != 0;
    const int noreplace = (flags & TL_MAP_FIXED_NOREPLACE) != 0;
    if (noreplace && (!addr || (addr & 4095ull)))
        return -22;
    if (!anonymous) {
        if (fd < 3 || fd >= TL_GUEST_FD_COUNT || !tl_guest_files[fd].active)
            return -9; /* EBADF */
        if (offset & 4095ull) return -22;
    }
    uint32_t slot = TL_GUEST_MAP_COUNT;
    for (uint32_t i = 0; i < TL_GUEST_MAP_COUNT; ++i) {
        if (!tl_guest_maps[i].active) { slot = i; break; }
    }
    if (slot == TL_GUEST_MAP_COUNT) return -12; /* ENOMEM */

    /* First allocate RW for safe file copy, then set the requested protection.
     * No writable/executable page is created. VM_RELEASE frees the entire
     * reservation; partial Linux munmap is intentionally not supported yet. */
    uint64_t requested = addr ? page_down(addr) : 0;
    int64_t base = tk6(TWEAK_SYS_VM_RESERVE, requested, size,
                       TWEAK_PROT_READ | TWEAK_PROT_WRITE, TWEAK_VM_COMMIT, 0, 0);
    if (base < 0 && noreplace && base == -TWEAK_ERR_STATE) return -17; /* EEXIST */
    if (base < 0 && !noreplace && requested)
        base = tk6(TWEAK_SYS_VM_RESERVE, 0, size,
                   TWEAK_PROT_READ | TWEAK_PROT_WRITE, TWEAK_VM_COMMIT, 0, 0);
    if (base < 0) return tl_linux_error(base);

    if (!anonymous) {
        uint64_t count = size;
        uint64_t pos = 0;
        while (pos < count) {
            uint64_t part = count - pos;
            if (part > (1ull << 20)) part = (1ull << 20);
            int64_t n = tk6(TWEAK_SYS_FILE_READ,
                            (uint64_t)tl_guest_files[fd].handle,
                            (uint64_t)base + pos, part, offset + pos, 0, 0);
            if (n < 0) {
                (void)tk3(TWEAK_SYS_VM_RELEASE, (uint64_t)base, 0, 0);
                return tl_linux_error(n);
            }
            if (n == 0) break; /* Zero-filled past EOF. */
            pos += (uint64_t)n;
        }
    }
    if (prot != (TWEAK_PROT_READ | TWEAK_PROT_WRITE)) {
        int64_t p = tk3(TWEAK_SYS_VM_PROTECT, (uint64_t)base, size, prot);
        if (p < 0) {
            (void)tk3(TWEAK_SYS_VM_RELEASE, (uint64_t)base, 0, 0);
            return tl_linux_error(p);
        }
    }
    tl_guest_maps[slot].base = (uint64_t)base;
    tl_guest_maps[slot].size = size;
    tl_guest_maps[slot].active = 1;
    return base;
}

static int64_t tl_linux_mprotect(uint64_t addr, uint64_t length, uint64_t prot) {
    if ((addr & 4095ull) || !length || length > TL_MAP_MAX ||
        length > UINT64_MAX - 4095ull || (prot & ~7ull) ||
        ((prot & 2ull) && (prot & 4ull)))
        return -22;
    uint64_t size = page_up(length);
    if (size > TL_MAP_MAX) return -22;
    int owned = 0;
    for (uint32_t i = 0; i < TL_GUEST_MAP_COUNT; ++i) {
        const struct tl_guest_map *m = &tl_guest_maps[i];
        if (m->active && addr >= m->base && addr - m->base < m->size &&
            size <= m->size - (addr - m->base)) {
            owned = 1;
            break;
        }
    }
    if (!owned) return -12; /* ENOMEM: address range not a guest mapping */
    int64_t r = tk3(TWEAK_SYS_VM_PROTECT, addr, size, prot);
    return r < 0 ? tl_linux_error(r) : 0;
}

static int64_t tl_linux_munmap(uint64_t addr, uint64_t length) {
    if ((addr & 4095ull) || !length || length > TL_MAP_MAX ||
        length > UINT64_MAX - 4095ull) return -22;
    uint64_t size = page_up(length);
    for (uint32_t i = 0; i < TL_GUEST_MAP_COUNT; ++i) {
        struct tl_guest_map *m = &tl_guest_maps[i];
        if (!m->active || m->base != addr) continue;
        if (m->size != size) return -95; /* partial munmap not supported */
        int64_t r = tk3(TWEAK_SYS_VM_RELEASE, addr, 0, 0);
        if (r < 0) return tl_linux_error(r);
        m->active = 0;
        return 0;
    }
    return -22; /* EINVAL for untracked address */
}

#endif

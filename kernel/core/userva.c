#include "tweak/userva.h"
#include "tweak/elf.h"
#include "tweak/layout.h"
#include "tweak/syscall.h"

int tweak_syscall_supported(u64 id) {
    return id < TWEAK_SYS_COUNT;
}

int user_span_ok(u64 addr, u64 len) {
    if (len == 0 || len > (16ULL << 20)) {
        return -1;
    }
    if (addr >= TWEAK_USER_LIMIT) {
        return -1;
    }
    if (addr + len < addr) {
        return -1;
    }
    if (addr + len > TWEAK_USER_LIMIT) {
        return -1;
    }
    return 0;
}

int user_pte_flags(u32 pf, u64 *out) {
    if (out == 0) {
        return -1;
    }
    if ((pf & (TWEAK_PF_R | TWEAK_PF_W | TWEAK_PF_X)) == 0) {
        return -1;
    }
    u64 flags = TWEAK_VMM_USER;
    if (pf & TWEAK_PF_W) {
        flags |= TWEAK_VMM_WRITE;
    }
    if ((pf & TWEAK_PF_X) == 0) {
        flags |= TWEAK_VMM_NX;
    }
    *out = flags;
    return 0;
}

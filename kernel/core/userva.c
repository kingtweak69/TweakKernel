#include "tweak/userva.h"
#include "tweak/elf.h"
#include "tweak/layout.h"
#include "tweak/syscall.h"

int tweak_syscall_supported(u64 id) {
    return id < TWEAK_SYS_COUNT;
}

int user_canonical(u64 addr) {
    return (addr >> 47) == 0;
}

int user_span_ok(u64 addr, u64 len) {
    if (len == 0 || len > (16ULL << 20)) {
        return -1;
    }
    if (!user_canonical(addr) || addr >= TWEAK_USER_LIMIT) {
        return -1;
    }
    if (addr + len < addr) {
        return -1;
    }
    if (addr + len > TWEAK_USER_LIMIT || !user_canonical(addr + len - 1)) {
        return -1;
    }
    return 0;
}

int user_span_pages(u64 addr, u64 len, u64 *pages_out) {
    if (pages_out == 0 || user_span_ok(addr, len) != 0) {
        return -1;
    }
    u64 first = addr >> 12;
    u64 last = (addr + len - 1) >> 12;
    *pages_out = last - first + 1;
    return 0;
}

int user_pte_flags(u32 pf, u64 *out) {
    if (out == 0) {
        return -1;
    }
    if ((pf & (TWEAK_PF_R | TWEAK_PF_W | TWEAK_PF_X)) == 0) {
        return -1;
    }
    if ((pf & TWEAK_PF_W) && (pf & TWEAK_PF_X)) {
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

int user_pte_chain_ok(u64 pml4e, u64 pdpte, u64 pde, u64 pte, int write) {
    u64 levels[4];
    levels[0] = pml4e;
    levels[1] = pdpte;
    levels[2] = pde;
    levels[3] = pte;
    for (int i = 0; i < 4; i++) {
        if ((levels[i] & TWEAK_VMM_PRESENT) == 0 || (levels[i] & TWEAK_VMM_USER) == 0) {
            return -1;
        }
        /* Bit 7 is PS above the leaf (huge pages are never user maps) but
         * the PAT bit in a 4 KiB leaf (M7: write-combining device maps). */
        if (i < 3 && (levels[i] & TWEAK_VMM_PS)) {
            return -1;
        }
        if (write && (levels[i] & TWEAK_VMM_WRITE) == 0) {
            return -1;
        }
    }
    return 0;
}

int user_resume_sysret_ok(u64 rip, u64 rflags, u64 cs) {
    if (cs != TWEAK_USER_CS || !user_canonical(rip)) {
        return 0;
    }
    /* Bit 1 is reserved and must be set. SYSRET cannot safely restore the rest. */
    if ((rflags & 2ULL) == 0) {
        return 0;
    }
    const u64 banned = (3ULL << 12) | (1ULL << 14) | (1ULL << 16) | (1ULL << 17) | (1ULL << 19) | (1ULL << 20);
    if (rflags & banned) {
        return 0;
    }
    return 1;
}

int user_fault_contained(u64 vector, u64 cs) {
    if ((cs & 3ULL) != 3ULL) {
        return 0;
    }
    /* Synchronous user-caused faults, never NMI/#DF/#MC. */
    return vector == 0 || vector == 1 || vector == 3 || vector == 4 ||
           vector == 5 || vector == 6 || vector == 7 || vector == 10 ||
           vector == 11 || vector == 12 || vector == 13 || vector == 14 ||
           vector == 16 || vector == 17 || vector == 19;
}

int user_map_txn_begin(UserMapTxn *txn, u64 cursor, u64 window_base, u64 window_limit, u64 len) {
    if (txn == 0 || len == 0 || len > (1024ULL * 1024ULL)) {
        return -1;
    }
    if (((cursor | window_base | window_limit) & 4095) ||
        window_limit > TWEAK_USER_LIMIT || window_base >= window_limit ||
        cursor < window_base || cursor > window_limit) {
        return -1;
    }
    u64 bytes = (len + TWEAK_PAGE_SIZE - 1) & ~(TWEAK_PAGE_SIZE - 1);
    if (bytes == 0 || bytes > window_limit - cursor || cursor + bytes < cursor) {
        return -1;
    }
    txn->base = cursor;
    txn->bytes = bytes;
    txn->need = (u32)(bytes / TWEAK_PAGE_SIZE);
    txn->got = 0;
    return txn->need == 0 ? -1 : 0;
}

void user_map_txn_note(UserMapTxn *txn) {
    if (txn == 0 || txn->got >= txn->need) {
        return;
    }
    txn->got++;
}

int user_map_txn_finish(UserMapTxn *txn, u64 *cursor, int handle_ok) {
    if (txn == 0 || cursor == 0 || !handle_ok || txn->need == 0 || txn->got != txn->need) {
        return -1;
    }
    if (*cursor != txn->base || txn->base + txn->bytes < txn->base) {
        return -1;
    }
    *cursor = txn->base + txn->bytes;
    return 0;
}

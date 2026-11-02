#include "tweak/userelf.h"
#include "tweak/elf.h"
#include "tweak/layout.h"
#include "tweak/string.h"
#include "tweak/userva.h"

typedef struct TWEAK_PACKED {
    u8 ident[16];
    u16 type;
    u16 machine;
    u32 version;
    u64 entry;
    u64 phoff;
    u64 shoff;
    u32 flags;
    u16 ehsize;
    u16 phentsize;
    u16 phnum;
    u16 shentsize;
    u16 shnum;
    u16 shstrndx;
} UserEhdr;

typedef struct TWEAK_PACKED {
    u32 type;
    u32 flags;
    u64 offset;
    u64 vaddr;
    u64 paddr;
    u64 filesz;
    u64 memsz;
    u64 align;
} UserPhdr;

static int range_ok(u64 off, u64 len, u64 size) {
    if (len > size || off > size - len) {
        return 0;
    }
    return 1;
}

static int pages_overlap(u64 a, u64 asz, u64 b, u64 bsz) {
    u64 a_end = a + asz;
    u64 b_end = b + bsz;
    if (a_end < a || b_end < b) {
        return 1;
    }
    u64 a0 = a & ~0xFFFULL;
    u64 b0 = b & ~0xFFFULL;
    u64 a1 = (a_end + 0xFFF) & ~0xFFFULL;
    u64 b1 = (b_end + 0xFFF) & ~0xFFFULL;
    if (a1 < a0 || b1 < b0) {
        return 1;
    }
    return a0 < b1 && b0 < a1;
}

static int entry_executable(const UserElf *elf) {
    if (!user_canonical(elf->entry)) {
        return 0;
    }
    for (u32 i = 0; i < elf->segments; i++) {
        u64 begin = elf->vaddr[i];
        u64 end = begin + elf->memsz[i];
        if (elf->entry < begin || elf->entry >= end) {
            continue;
        }
        u32 flags = elf->flags[i];
        return (flags & TWEAK_PF_X) != 0 && (flags & TWEAK_PF_W) == 0;
    }
    return 0;
}

int userelf_validate(const void *image, u64 size, UserElf *out) {
    tweak_memset(out, 0, sizeof(*out));
    if (image == 0 || size < sizeof(UserEhdr)) {
        out->error = "image too small";
        return -1;
    }
    UserEhdr eh;
    tweak_memcpy(&eh, image, sizeof(eh));
    if (eh.ident[0] != 0x7F || eh.ident[1] != 'E' || eh.ident[2] != 'L' || eh.ident[3] != 'F') {
        out->error = "bad magic";
        return -1;
    }
    if (eh.ident[4] != 2 || eh.ident[5] != 1) {
        out->error = "not little-endian ELF64";
        return -1;
    }
    if (eh.machine != TWEAK_EM_X86_64 || eh.type != TWEAK_ET_EXEC) {
        out->error = "not an x86_64 ET_EXEC";
        return -1;
    }
    if (eh.phentsize != sizeof(UserPhdr) || eh.phnum == 0 || eh.phnum > 32) {
        out->error = "bad program headers";
        return -1;
    }
    if (!range_ok(eh.phoff, (u64)eh.phnum * eh.phentsize, size)) {
        out->error = "program headers out of range";
        return -1;
    }
    const u8 *base = image;
    /* The stack size decides where the image window ends, so read it first. */
    out->stack_pages = TWEAK_USER_STACK_PAGES;
    for (u16 i = 0; i < eh.phnum; i++) {
        UserPhdr ph;
        tweak_memcpy(&ph, base + eh.phoff + (u64)i * eh.phentsize, sizeof(ph));
        if (ph.type != TWEAK_PT_GNU_STACK || ph.memsz == 0) {
            continue;
        }
        if (ph.memsz > (u64)TWEAK_USER_STACK_MAX_PAGES * TWEAK_PAGE_SIZE) {
            out->error = "stack size is too large";
            return -1;
        }
        u32 pages = (u32)((ph.memsz + TWEAK_PAGE_SIZE - 1) / TWEAK_PAGE_SIZE);
        out->stack_pages = pages < TWEAK_USER_STACK_PAGES ? TWEAK_USER_STACK_PAGES : pages;
    }
    u64 stack_floor = TWEAK_USER_STACK_TOP - ((u64)out->stack_pages * TWEAK_PAGE_SIZE);
    for (u16 i = 0; i < eh.phnum; i++) {
        UserPhdr ph;
        tweak_memcpy(&ph, base + eh.phoff + (u64)i * eh.phentsize, sizeof(ph));
        if (ph.type == TWEAK_PT_INTERP || ph.type == TWEAK_PT_DYNAMIC) {
            out->error = "dynamic linking is not allowed";
            return -1;
        }
        if (ph.type != TWEAK_PT_LOAD || ph.memsz == 0) {
            continue;
        }
        if (!range_ok(ph.offset, ph.filesz, size) || ph.filesz > ph.memsz) {
            out->error = "segment out of range";
            return -1;
        }
        if ((ph.vaddr & 0xFFF) != 0 || (ph.offset & 0xFFF) != (ph.vaddr & 0xFFF)) {
            out->error = "segment is not page aligned";
            return -1;
        }
        if ((ph.flags & TWEAK_PF_W) && (ph.flags & TWEAK_PF_X)) {
            out->error = "segment is writable and executable";
            return -1;
        }
        if ((ph.flags & (TWEAK_PF_R | TWEAK_PF_W | TWEAK_PF_X)) == 0) {
            out->error = "segment has no access";
            return -1;
        }
        if (ph.memsz > stack_floor - TWEAK_USER_IMAGE || ph.vaddr + ph.memsz < ph.vaddr) {
            out->error = "segment size is invalid";
            return -1;
        }
        /* The size check above rules out wrapping, and [IMAGE, floor) is
         * canonical user space, so these bounds make the span valid. (Not
         * user_span_ok: its 16 MiB limit is for syscall copies, and a
         * segment may fill the whole M6 window.) */
        if (ph.vaddr < TWEAK_USER_IMAGE || ph.vaddr + ph.memsz > stack_floor) {
            out->error = "segment is outside the user image window";
            return -1;
        }
        for (u32 prev = 0; prev < out->segments; prev++) {
            if (pages_overlap(out->vaddr[prev], out->memsz[prev], ph.vaddr, ph.memsz)) {
                out->error = "segments overlap";
                return -1;
            }
        }
        if (out->segments >= USER_ELF_SEGMENTS) {
            out->error = "too many segments";
            return -1;
        }
        u32 n = out->segments++;
        out->vaddr[n] = ph.vaddr;
        out->memsz[n] = ph.memsz;
        out->filesz[n] = ph.filesz;
        out->offset[n] = ph.offset;
        out->flags[n] = ph.flags;
    }
    if (out->segments == 0) {
        out->error = "no PT_LOAD";
        return -1;
    }
    out->entry = eh.entry;
    if (!entry_executable(out)) {
        out->error = "entry is not in an executable PT_LOAD";
        return -1;
    }
    return 0;
}

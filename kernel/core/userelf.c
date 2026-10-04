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

static int entry_in_segment(const UserElf *elf) {
    for (u32 i = 0; i < elf->segments; i++) {
        u64 begin = elf->vaddr[i];
        u64 end = begin + elf->memsz[i];
        if (elf->entry >= begin && elf->entry < end) {
            return 1;
        }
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
    if (eh.machine != TWEAK_EM_X86_64 || (eh.type != TWEAK_ET_EXEC && eh.type != 3)) {
        out->error = "not an x86_64 executable";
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
    for (u16 i = 0; i < eh.phnum; i++) {
        UserPhdr ph;
        tweak_memcpy(&ph, base + eh.phoff + (u64)i * eh.phentsize, sizeof(ph));
        if (ph.type == TWEAK_PT_INTERP) {
            out->error = "PT_INTERP is not allowed";
            return -1;
        }
        if (ph.type != TWEAK_PT_LOAD || ph.memsz == 0) {
            continue;
        }
        if (!range_ok(ph.offset, ph.filesz, size) || ph.filesz > ph.memsz) {
            out->error = "segment out of range";
            return -1;
        }
        if ((ph.vaddr & 0xFFF) != 0) {
            out->error = "segment is not page aligned";
            return -1;
        }
        if (ph.memsz > (16ULL << 20) || ph.vaddr + ph.memsz < ph.vaddr) {
            out->error = "segment size is invalid";
            return -1;
        }
        u64 stack_floor = TWEAK_USER_STACK_TOP - ((u64)TWEAK_USER_STACK_PAGES * TWEAK_PAGE_SIZE);
        if (user_span_ok(ph.vaddr, ph.memsz) != 0 || ph.vaddr < TWEAK_USER_IMAGE ||
            ph.vaddr + ph.memsz > stack_floor) {
            out->error = "segment is outside the user image window";
            return -1;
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
    if (!entry_in_segment(out)) {
        out->error = "entry is outside PT_LOAD";
        return -1;
    }
    return 0;
}

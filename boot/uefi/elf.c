#include "tweak/elf.h"
#include "tweak/string.h"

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
} Elf64Ehdr;

typedef struct TWEAK_PACKED {
    u32 type;
    u32 flags;
    u64 offset;
    u64 vaddr;
    u64 paddr;
    u64 filesz;
    u64 memsz;
    u64 align;
} Elf64Phdr;

static int range_ok(u64 off, u64 len, u64 size) {
    if (len > size) {
        return 0;
    }
    if (off > size - len) {
        return 0;
    }
    return 1;
}

int elf64_inspect(const void *image, u64 size, ElfLoaded *out) {
    tweak_memset(out, 0, sizeof(*out));
    if (image == 0 || size < sizeof(Elf64Ehdr)) {
        out->error = "image too small";
        return -1;
    }
    Elf64Ehdr eh;
    tweak_memcpy(&eh, image, sizeof(eh));
    if (eh.ident[0] != 0x7F || eh.ident[1] != 'E' || eh.ident[2] != 'L' || eh.ident[3] != 'F') {
        out->error = "bad magic";
        return -1;
    }
    if (eh.ident[4] != 2 || eh.ident[5] != 1) {
        out->error = "not little-endian ELF64";
        return -1;
    }
    if (eh.ident[7] != 0) {
        out->error = "OS ABI is not SYSV/none";
        return -1;
    }
    if (eh.type != TWEAK_ET_EXEC || eh.machine != TWEAK_EM_X86_64) {
        out->error = "not an x86_64 executable";
        return -1;
    }
    if ((eh.entry & 0xFFFF000000000000ULL) != 0xFFFF000000000000ULL) {
        out->error = "entry is not in the higher half";
        return -1;
    }
    if (eh.phentsize != sizeof(Elf64Phdr) || eh.phnum == 0) {
        out->error = "bad program headers";
        return -1;
    }
    if (!range_ok(eh.phoff, (u64)eh.phnum * eh.phentsize, size)) {
        out->error = "program headers out of range";
        return -1;
    }
    out->entry = eh.entry;
    out->phys_lo = ~0ULL;
    out->phys_hi = 0;
    const u8 *base = image;
    for (u16 i = 0; i < eh.phnum; i++) {
        Elf64Phdr ph;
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
        if ((ph.vaddr & 0xFFF) != 0 || (ph.paddr & 0xFFF) != 0) {
            out->error = "segment is not page aligned";
            return -1;
        }
        if (out->segment_count >= TWEAK_MAX_SEGMENTS) {
            out->error = "too many segments";
            return -1;
        }
        LoadedSegment *seg = &out->segments[out->segment_count++];
        seg->vaddr = ph.vaddr;
        seg->paddr = ph.paddr;
        seg->memsz = ph.memsz;
        seg->flags = ph.flags;
        if (ph.paddr < out->phys_lo) {
            out->phys_lo = ph.paddr;
        }
        u64 end = ph.paddr + ((ph.memsz + 0xFFF) & ~0xFFFULL);
        if (end > out->phys_hi) {
            out->phys_hi = end;
        }
    }
    if (out->segment_count == 0) {
        out->error = "no PT_LOAD";
        return -1;
    }
    return 0;
}

int elf64_load(const void *image, u64 size, ElfAllocFn alloc_fixed, void *ctx, ElfLoaded *out) {
    if (elf64_inspect(image, size, out) != 0) {
        return -1;
    }
    Elf64Ehdr eh;
    tweak_memcpy(&eh, image, sizeof(eh));
    const u8 *base = image;
    u32 seen = 0;
    for (u16 i = 0; i < eh.phnum; i++) {
        Elf64Phdr ph;
        tweak_memcpy(&ph, base + eh.phoff + (u64)i * eh.phentsize, sizeof(ph));
        if (ph.type != TWEAK_PT_LOAD || ph.memsz == 0) {
            continue;
        }
        u64 bytes = (ph.memsz + 0xFFF) & ~0xFFFULL;
        if (alloc_fixed == 0 || alloc_fixed(ph.paddr, bytes, ctx) != 0) {
            out->error = "physical allocate failed";
            return -2;
        }
        u8 *dst = (u8 *)(uptr)ph.paddr;
        tweak_memcpy(dst, base + ph.offset, ph.filesz);
        if (bytes > ph.filesz) {
            tweak_memset(dst + ph.filesz, 0, bytes - ph.filesz);
        }
        seen++;
    }
    if (seen != out->segment_count) {
        out->error = "segment count mismatch";
        return -3;
    }
    return 0;
}

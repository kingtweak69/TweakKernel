#include "tweak/pe.h"

#include "tweak/string.h"
#include "tweak/syscall.h"

/* PE32+ parsing and layout. See include/tweak/pe.h for the policy. Offsets
 * below are from the PE/COFF specification; the structures are read field by
 * field (little-endian, unaligned) instead of cast, so a hostile header can
 * never cause a misaligned or out-of-bounds load. */

#define PAGE 4096ULL

#define MACHINE_I386 0x014Cu
#define MACHINE_AMD64 0x8664u
#define MAGIC_PE32 0x010Bu
#define MAGIC_PE32P 0x020Bu

#define SCN_CNT_UNINIT 0x00000080u
#define SCN_MEM_EXECUTE 0x20000000u
#define SCN_MEM_READ 0x40000000u
#define SCN_MEM_WRITE 0x80000000u

#define REL_ABSOLUTE 0u
#define REL_HIGHLOW 3u
#define REL_DIR64 10u

static u16 rd16(const u8 *p) {
    return (u16)(p[0] | (p[1] << 8));
}
static u32 rd32(const u8 *p) {
    return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24);
}
static u64 rd64(const u8 *p) {
    return (u64)rd32(p) | ((u64)rd32(p + 4) << 32);
}

static int pow2(u64 v) {
    return v && (v & (v - 1)) == 0;
}

static u64 page_up(u64 v) {
    return (v + PAGE - 1) & ~(PAGE - 1);
}

static int fail(PeImage *out, int err, const char *why) {
    out->error = why;
    return err;
}

int pe_parse(const u8 *hdr, u64 hdr_len, u64 file_size, PeImage *out) {
    tweak_memset(out, 0, sizeof(*out));
    if (!hdr || hdr_len > file_size || hdr_len < 0x40 || hdr[0] != 'M' || hdr[1] != 'Z') {
        return fail(out, PE_E_FORMAT, "not an MZ image");
    }
    u64 nt = rd32(hdr + 0x3C);
    /* Signature (4) + COFF header (20) + the PE32 magic must be readable. */
    if (nt < 0x40 || (nt & 3) || nt + 24 + 2 > hdr_len) {
        return fail(out, PE_E_FORMAT, "bad e_lfanew");
    }
    const u8 *pe = hdr + nt;
    if (pe[0] != 'P' || pe[1] != 'E' || pe[2] || pe[3]) {
        return fail(out, PE_E_FORMAT, "no PE signature");
    }
    const u8 *coff = pe + 4;
    u16 machine = rd16(coff + 0);
    u16 nsect = rd16(coff + 2);
    u16 optsize = rd16(coff + 16);
    u16 chars = rd16(coff + 18);
    const u8 *opt = coff + 20;
    u16 magic = rd16(opt);
    if (machine == MACHINE_I386 || magic == MAGIC_PE32) {
        return fail(out, PE_E_32BIT, "32-bit (PE32) image");
    }
    if (machine != MACHINE_AMD64) {
        return fail(out, PE_E_MACHINE, "not an x86-64 image");
    }
    if (magic != MAGIC_PE32P) {
        return fail(out, PE_E_FORMAT, "bad optional header magic");
    }
    if (!(chars & PE_FILE_EXECUTABLE)) {
        return fail(out, PE_E_FORMAT, "not marked executable");
    }
    /* PE32+ optional header: 112 fixed bytes, then the data directories. */
    if (optsize < 112 || nt + 24 + (u64)optsize > hdr_len) {
        return fail(out, PE_E_FORMAT, "truncated optional header");
    }
    u32 ndirs = rd32(opt + 108);
    if (ndirs > PE_DIRS || 112 + (u64)ndirs * 8 > optsize) {
        return fail(out, PE_E_FORMAT, "bad data directory count");
    }
    if (nsect == 0 || nsect > PE_MAX_SECTIONS) {
        return fail(out, PE_E_LIMIT, "section count");
    }
    u64 shdr = nt + 24 + optsize;
    if (shdr + (u64)nsect * 40 > hdr_len) {
        return fail(out, PE_E_FORMAT, "truncated section table");
    }

    out->entry_rva = rd32(opt + 16);
    out->image_base = rd64(opt + 24);
    out->section_align = rd32(opt + 32);
    out->file_align = rd32(opt + 36);
    u64 size_of_image = rd32(opt + 56);
    out->headers_size = rd32(opt + 60);
    out->subsystem = rd16(opt + 68);
    out->dll_characteristics = rd16(opt + 70);
    out->stack_reserve = rd64(opt + 72);
    out->stack_commit = rd64(opt + 80);
    out->characteristics = chars;
    out->nsect = nsect;

    if (out->section_align < PAGE || !pow2(out->section_align)) {
        return fail(out, PE_E_POLICY, "section alignment below 4 KiB");
    }
    if (!pow2(out->file_align) || out->file_align < 512 || out->file_align > 65536 ||
        out->file_align > out->section_align) {
        return fail(out, PE_E_FORMAT, "bad file alignment");
    }
    if (out->image_base == 0 || (out->image_base & 0xFFFF)) {
        return fail(out, PE_E_FORMAT, "image base not 64 KiB aligned");
    }
    out->size_of_image = page_up(size_of_image);
    if (out->size_of_image == 0 || out->size_of_image > PE_IMAGE_MAX) {
        return fail(out, PE_E_LIMIT, "SizeOfImage");
    }
    if (out->headers_size == 0 || out->headers_size > file_size || out->headers_size > out->size_of_image ||
        out->headers_size < shdr + (u64)nsect * 40) {
        return fail(out, PE_E_FORMAT, "SizeOfHeaders");
    }
    if (out->stack_commit > out->stack_reserve) {
        out->stack_commit = out->stack_reserve;
    }
    for (u32 i = 0; i < ndirs; i++) {
        u32 rva = rd32(opt + 112 + i * 8);
        u32 size = rd32(opt + 116 + i * 8);
        /* The security directory (4) holds a file offset, not an RVA. */
        if (i != 4 && size && ((u64)rva + size > out->size_of_image || rva == 0)) {
            return fail(out, PE_E_FORMAT, "data directory outside image");
        }
        out->dir[i].rva = rva;
        out->dir[i].size = size;
    }

    u64 prev_end = page_up(out->headers_size);
    for (u32 i = 0; i < nsect; i++) {
        const u8 *s = hdr + shdr + (u64)i * 40;
        PeSection *ps = &out->sect[i];
        tweak_memcpy(ps->name, s, 8);
        ps->name[8] = 0;
        u64 vsize = rd32(s + 8);
        u64 rva = rd32(s + 12);
        u64 raw_size = rd32(s + 16);
        u64 raw_off = rd32(s + 20);
        u32 fl = rd32(s + 36);
        if (fl & SCN_CNT_UNINIT) {
            raw_size = 0; /* .bss-like: never read from the file */
        }
        if (vsize == 0) {
            vsize = raw_size;
        }
        if (vsize == 0) {
            return fail(out, PE_E_FORMAT, "empty section");
        }
        if ((rva & (out->section_align - 1)) || rva < prev_end) {
            return fail(out, PE_E_FORMAT, "section out of order or overlapping");
        }
        u64 mapped = page_up(vsize);
        if (rva + mapped > out->size_of_image) {
            return fail(out, PE_E_FORMAT, "section outside SizeOfImage");
        }
        if (raw_size > mapped) {
            raw_size = mapped; /* file padding past VirtualSize is not mapped */
        }
        if (raw_size && (raw_off + raw_size > file_size || raw_off < out->headers_size)) {
            return fail(out, PE_E_FORMAT, "section data outside file");
        }
        u32 prot = 0;
        prot |= (fl & SCN_MEM_READ) ? TWEAK_PROT_READ : 0;
        prot |= (fl & SCN_MEM_WRITE) ? TWEAK_PROT_WRITE | TWEAK_PROT_READ : 0;
        prot |= (fl & SCN_MEM_EXECUTE) ? TWEAK_PROT_EXEC | TWEAK_PROT_READ : 0;
        if ((prot & TWEAK_PROT_WRITE) && (prot & TWEAK_PROT_EXEC)) {
            return fail(out, PE_E_POLICY, "writable and executable section");
        }
        if (prot == 0) {
            prot = TWEAK_PROT_READ;
        }
        ps->rva = (u32)rva;
        ps->vsize = (u32)mapped;
        ps->raw_off = (u32)raw_off;
        ps->raw_size = (u32)raw_size;
        ps->prot = prot;
        ps->flags = fl;
        prev_end = rva + mapped;
    }
    if (out->entry_rva) {
        int ok = 0;
        for (u32 i = 0; i < nsect && !ok; i++) {
            const PeSection *ps = &out->sect[i];
            ok = (ps->prot & TWEAK_PROT_EXEC) && out->entry_rva >= ps->rva && out->entry_rva < ps->rva + ps->vsize;
        }
        if (!ok) {
            return fail(out, PE_E_FORMAT, "entry point not in an executable section");
        }
    } else if (!(chars & PE_FILE_DLL)) {
        return fail(out, PE_E_FORMAT, "executable without an entry point");
    }
    return PE_OK;
}

/* Copies len bytes at image offset rva from src into the page array. */
static int put(PePageFn page, void *pctx, u64 rva, const u8 *src, u64 len) {
    while (len) {
        u8 *p = page(pctx, rva / PAGE);
        if (!p) {
            return -1;
        }
        u64 in = rva % PAGE;
        u64 n = PAGE - in < len ? PAGE - in : len;
        tweak_memcpy(p + in, src, n);
        src += n;
        rva += n;
        len -= n;
    }
    return 0;
}

static int copy_file(PeReadFn read, void *rctx, u64 off, u64 len, PePageFn page, void *pctx, u64 rva) {
    /* Read straight into each destination page: no bounce buffer, and a
     * partial page is fine because the pages start zeroed. */
    while (len) {
        u8 *p = page(pctx, rva / PAGE);
        if (!p) {
            return PE_E_IO;
        }
        u64 in = rva % PAGE;
        u64 n = PAGE - in < len ? PAGE - in : len;
        if (read(rctx, off, p + in, n) != 0) {
            return PE_E_IO;
        }
        off += n;
        rva += n;
        len -= n;
    }
    return PE_OK;
}

int pe_load(const PeImage *pe, PeReadFn read, void *rctx, PePageFn page, void *pctx) {
    int rc = copy_file(read, rctx, 0, pe->headers_size, page, pctx, 0);
    for (u32 i = 0; rc == PE_OK && i < pe->nsect; i++) {
        const PeSection *s = &pe->sect[i];
        if (s->raw_size) {
            rc = copy_file(read, rctx, s->raw_off, s->raw_size, page, pctx, s->rva);
        }
    }
    return rc;
}

static int get(PePageFn page, void *pctx, u64 rva, u8 *dst, u64 len) {
    while (len) {
        u8 *p = page(pctx, rva / PAGE);
        if (!p) {
            return -1;
        }
        u64 in = rva % PAGE;
        u64 n = PAGE - in < len ? PAGE - in : len;
        tweak_memcpy(dst, p + in, n);
        dst += n;
        rva += n;
        len -= n;
    }
    return 0;
}

int pe_relocatable(const PeImage *pe) {
    return !(pe->characteristics & PE_FILE_RELOCS_STRIPPED) && pe->dir[PE_DIR_BASERELOC].size >= 8;
}

int pe_relocate(const PeImage *pe, u64 new_base, PePageFn page, void *pctx) {
    u64 delta = new_base - pe->image_base;
    if (delta == 0) {
        return PE_OK;
    }
    if (!pe_relocatable(pe)) {
        return PE_E_RELOC;
    }
    u64 at = pe->dir[PE_DIR_BASERELOC].rva;
    u64 end = at + pe->dir[PE_DIR_BASERELOC].size;
    while (at + 8 <= end) {
        u8 h[8];
        if (get(page, pctx, at, h, 8)) {
            return PE_E_RELOC;
        }
        u64 block_rva = rd32(h);
        u64 block_size = rd32(h + 4);
        if (block_size < 8 || (block_size & 1) || at + block_size > end || (block_rva & (PAGE - 1)) ||
            block_rva >= pe->size_of_image) {
            return PE_E_RELOC;
        }
        for (u64 e = at + 8; e + 2 <= at + block_size; e += 2) {
            u8 w[2];
            if (get(page, pctx, e, w, 2)) {
                return PE_E_RELOC;
            }
            u16 ent = rd16(w);
            u32 type = ent >> 12;
            u64 target = block_rva + (ent & 0xFFFu);
            if (type == REL_ABSOLUTE) {
                continue;
            }
            u64 width = type == REL_DIR64 ? 8 : type == REL_HIGHLOW ? 4 : 0;
            if (width == 0 || target + width > pe->size_of_image) {
                return PE_E_RELOC;
            }
            u8 v[8];
            if (get(page, pctx, target, v, width)) {
                return PE_E_RELOC;
            }
            if (width == 8) {
                u64 x = rd64(v) + delta;
                for (int b = 0; b < 8; b++) {
                    v[b] = (u8)(x >> (8 * b));
                }
            } else {
                u32 x = rd32(v) + (u32)delta;
                for (int b = 0; b < 4; b++) {
                    v[b] = (u8)(x >> (8 * b));
                }
            }
            if (put(page, pctx, target, v, width)) {
                return PE_E_RELOC;
            }
        }
        at += block_size;
    }
    return PE_OK;
}

u32 pe_page_prot(const PeImage *pe, u64 index) {
    u64 rva = index * PAGE;
    if (rva < page_up(pe->headers_size)) {
        return TWEAK_PROT_READ;
    }
    for (u32 i = 0; i < pe->nsect; i++) {
        const PeSection *s = &pe->sect[i];
        if (rva >= s->rva && rva < (u64)s->rva + s->vsize) {
            return s->prot;
        }
    }
    return 0;
}

const char *pe_strerror(int err) {
    switch (err) {
    case PE_OK:
        return "ok";
    case PE_E_FORMAT:
        return "malformed PE";
    case PE_E_32BIT:
        return "32-bit PE";
    case PE_E_MACHINE:
        return "wrong machine";
    case PE_E_LIMIT:
        return "image too large";
    case PE_E_POLICY:
        return "image violates W^X/alignment policy";
    case PE_E_IO:
        return "read failed";
    case PE_E_RELOC:
        return "relocation failed";
    default:
        return "unknown";
    }
}

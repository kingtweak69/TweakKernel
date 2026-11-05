#include "tweak/elfexe.h"

#include "tweak/string.h"
#include "tweak/syscall.h"

/* Static ELF64 executables. See include/tweak/elfexe.h. Every header field
 * is untrusted and read field by field. */

#define PAGE 4096ULL

#define ET_EXEC 2u
#define ET_DYN 3u
#define EM_X86_64 62u
#define PT_LOAD 1u
#define PT_DYNAMIC 2u
#define PT_INTERP 3u
#define PT_NOTE 4u
#define PT_TLS 7u
#define NT_GNU_ABI_TAG 1u
#define ELF_NOTE_OS_LINUX 0u
#define ELFOSABI_LINUX 3u
#define PF_X 1u
#define PF_W 2u
#define PF_R 4u

#define DT_NULL 0
#define DT_NEEDED 1
#define DT_PLTRELSZ 2
#define DT_RELA 7
#define DT_RELASZ 8
#define DT_RELAENT 9
#define DT_REL 17
#define DT_RELSZ 18
#define DT_PLTREL 20
#define DT_JMPREL 23
#define DT_RELR 36

#define R_X86_64_NONE 0u
#define R_X86_64_RELATIVE 8u

static u16 rd16(const u8 *p) {
    return (u16)(p[0] | (p[1] << 8));
}
static u32 rd32(const u8 *p) {
    return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24);
}
static u64 rd64(const u8 *p) {
    return (u64)rd32(p) | ((u64)rd32(p + 4) << 32);
}

static int fail(ElfExe *e, int err, const char *why) {
    e->error = why;
    return err;
}

/* NT_GNU_ABI_TAG with OS = Linux. namesz includes the trailing NUL ("GNU"). */
static int notes_say_linux(const u8 *buf, u64 len) {
    u64 o = 0;
    while (o + 12 <= len) {
        u32 namesz = rd32(buf + o);
        u32 descsz = rd32(buf + o + 4);
        u32 type = rd32(buf + o + 8);
        u64 name = o + 12;
        if (namesz > len || name > len - namesz) {
            return 0;
        }
        u64 desc = (name + namesz + 3) & ~3ULL;
        if (desc > len || descsz > len - desc) {
            return 0;
        }
        if (type == NT_GNU_ABI_TAG && namesz == 4 && descsz >= 4 && buf[name] == 'G' && buf[name + 1] == 'N' &&
            buf[name + 2] == 'U' && buf[name + 3] == 0 && rd32(buf + desc) == ELF_NOTE_OS_LINUX) {
            return 1;
        }
        u64 next = (desc + descsz + 3) & ~3ULL;
        if (next <= o) {
            return 0;
        }
        o = next;
    }
    return 0;
}

int elfexe_parse(const u8 *h, u64 hdr_len, u64 file_size, ElfExe *e) {
    tweak_memset(e, 0, sizeof(*e));
    if (!h || hdr_len < 64 || hdr_len > file_size || h[0] != 0x7F || h[1] != 'E' || h[2] != 'L' || h[3] != 'F') {
        return fail(e, ELFEXE_E_FORMAT, "not an ELF image");
    }
    if (h[4] != 2 || h[5] != 1 || rd16(h + 18) != EM_X86_64) {
        return fail(e, ELFEXE_E_MACHINE, "not little-endian ELF64 for x86-64");
    }
    u16 type = rd16(h + 16);
    if (type != ET_EXEC && type != ET_DYN) {
        return fail(e, ELFEXE_E_FORMAT, "not an executable");
    }
    e->pie = type == ET_DYN;
    e->entry = rd64(h + 24);
    u64 phoff = rd64(h + 32);
    u16 phentsize = rd16(h + 54);
    u16 phnum = rd16(h + 56);
    e->phoff = phoff;
    e->phentsize = phentsize;
    e->phnum = phnum;
    if (h[7] == ELFOSABI_LINUX) {
        e->linux_abi = 1;
    }
    if (phentsize != 56 || phnum == 0 || phnum > 64 || phoff > hdr_len || (u64)phnum * 56 > hdr_len - phoff) {
        return fail(e, ELFEXE_E_FORMAT, "bad program headers");
    }
    e->lo = ~0ULL;
    e->hi = 0;
    u64 tls_va = 0, tls_filesz = 0, tls_memsz = 0;
    int tls = 0;
    for (u32 i = 0; i < phnum; i++) {
        const u8 *ph = h + phoff + (u64)i * 56;
        u32 pt = rd32(ph);
        u32 fl = rd32(ph + 4);
        u64 off = rd64(ph + 8);
        u64 va = rd64(ph + 16);
        u64 filesz = rd64(ph + 32);
        u64 memsz = rd64(ph + 40);
        if (pt == PT_NOTE && off < hdr_len && filesz <= hdr_len - off && notes_say_linux(h + off, filesz)) {
            e->linux_abi = 1;
        }
        if (pt == PT_INTERP) {
            e->has_interp = 1;
            e->linux_abi = 1;
            return fail(e, ELFEXE_E_DYNAMIC, "needs an interpreter");
        }
        if (pt == PT_TLS && memsz) {
            /* Thread-local storage (0.16.6): the initial image sits inside a
             * PT_LOAD; the C library copies it for each thread. Only its
             * shape is checked here, and containment below. */
            u64 align = rd64(ph + 48);
            if (tls || filesz > memsz || (align & (align - 1)) || align > PAGE || memsz > (64u << 20)) {
                return fail(e, ELFEXE_E_FORMAT, "bad thread-local storage segment");
            }
            tls = 1;
            tls_va = va;
            tls_filesz = filesz;
            tls_memsz = memsz;
            continue;
        }
        if (pt == PT_DYNAMIC) {
            if (!e->pie) {
                return fail(e, ELFEXE_E_DYNAMIC, "dynamic section in ET_EXEC");
            }
            e->dyn_vaddr = va;
            e->dyn_size = memsz;
            continue;
        }
        if (pt != PT_LOAD || memsz == 0) {
            continue;
        }
        if (filesz > memsz || off > file_size || filesz > file_size - off) {
            return fail(e, ELFEXE_E_FORMAT, "segment outside the file");
        }
        if ((va & (PAGE - 1)) != (off & (PAGE - 1))) {
            return fail(e, ELFEXE_E_POLICY, "segment offset and address disagree mod 4 KiB");
        }
        if ((fl & PF_W) && (fl & PF_X)) {
            return fail(e, ELFEXE_E_POLICY, "writable and executable segment");
        }
        if (va + memsz < va || va + memsz > (1ULL << 47)) {
            return fail(e, ELFEXE_E_FORMAT, "segment address overflow");
        }
        if (e->nseg >= ELFEXE_SEGMENTS) {
            return fail(e, ELFEXE_E_POLICY, "too many segments");
        }
        u64 plo = va & ~(PAGE - 1);
        u64 phi = (va + memsz + PAGE - 1) & ~(PAGE - 1);
        for (u32 k = 0; k < e->nseg; k++) {
            const ElfExeSeg *o = &e->seg[k];
            u64 olo = o->vaddr & ~(PAGE - 1);
            u64 ohi = (o->vaddr + o->memsz + PAGE - 1) & ~(PAGE - 1);
            if (plo < ohi && olo < phi) {
                return fail(e, ELFEXE_E_POLICY, "segments share a page");
            }
        }
        ElfExeSeg *s = &e->seg[e->nseg++];
        s->vaddr = va;
        s->memsz = memsz;
        s->filesz = filesz;
        s->offset = off;
        s->prot = ((fl & (PF_R | PF_W | PF_X)) ? TWEAK_PROT_READ : 0) | ((fl & PF_W) ? TWEAK_PROT_WRITE : 0) |
                  ((fl & PF_X) ? TWEAK_PROT_EXEC : 0);
        if (s->prot == 0) {
            return fail(e, ELFEXE_E_POLICY, "segment has no access");
        }
        if (plo < e->lo) {
            e->lo = plo;
        }
        if (phi > e->hi) {
            e->hi = phi;
        }
    }
    if (tls) {
        int inside = 0;
        for (u32 k = 0; k < e->nseg && !inside; k++) {
            const ElfExeSeg *s = &e->seg[k];
            inside = tls_va >= s->vaddr && tls_va + tls_filesz >= tls_va && tls_va + tls_filesz <= s->vaddr + s->filesz;
        }
        if (!inside || tls_va + tls_memsz < tls_va) {
            return fail(e, ELFEXE_E_FORMAT, "thread-local storage outside the loaded image");
        }
    }
    if (e->nseg == 0) {
        return fail(e, ELFEXE_E_FORMAT, "no loadable segment");
    }
    if (e->hi - e->lo > ELFEXE_SPAN_MAX) {
        return fail(e, ELFEXE_E_POLICY, "image larger than 256 MiB");
    }
    int entry_ok = 0;
    for (u32 k = 0; k < e->nseg && !entry_ok; k++) {
        const ElfExeSeg *s = &e->seg[k];
        entry_ok = (s->prot & TWEAK_PROT_EXEC) && e->entry >= s->vaddr && e->entry < s->vaddr + s->memsz;
    }
    if (!entry_ok) {
        return fail(e, ELFEXE_E_FORMAT, "entry point not in an executable segment");
    }
    /* musl-gcc -static and busybox emit ET_EXEC, OSABI System V, and no GNU
     * ABI note. Tweak-native disk executables are PIE (ET_DYN). An ET_EXEC
     * that reached here has no PT_DYNAMIC, so it is a Linux static binary.
     * Embedded acceptance images are ET_EXEC too, but they are loaded by
     * userelf, not this parser's process path. */
    if (!e->linux_abi && type == ET_EXEC) {
        e->linux_abi = 1;
    }
    if (e->dyn_vaddr && (e->dyn_vaddr < e->lo || e->dyn_vaddr >= e->hi || e->dyn_size > e->hi - e->dyn_vaddr ||
                         e->dyn_size % 16)) {
        return fail(e, ELFEXE_E_FORMAT, "dynamic section outside the image");
    }
    return ELFEXE_OK;
}

static int copy_in(PeReadFn read, void *rctx, u64 off, u64 len, PePageFn page, void *pctx, u64 at) {
    while (len) {
        u8 *p = page(pctx, at / PAGE);
        if (!p) {
            return ELFEXE_E_IO;
        }
        u64 in = at % PAGE;
        u64 n = PAGE - in < len ? PAGE - in : len;
        if (read(rctx, off, p + in, n) != 0) {
            return ELFEXE_E_IO;
        }
        off += n;
        at += n;
        len -= n;
    }
    return ELFEXE_OK;
}

int elfexe_load(const ElfExe *e, PeReadFn read, void *rctx, PePageFn page, void *pctx) {
    for (u32 k = 0; k < e->nseg; k++) {
        const ElfExeSeg *s = &e->seg[k];
        if (s->filesz) {
            int rc = copy_in(read, rctx, s->offset, s->filesz, page, pctx, s->vaddr - e->lo);
            if (rc) {
                return rc;
            }
        }
    }
    return ELFEXE_OK;
}

/* Reads/writes len bytes at link address va through the page array. */
static int img_get(const ElfExe *e, PePageFn page, void *pctx, u64 va, u8 *dst, u64 len) {
    if (va < e->lo || va >= e->hi || len > e->hi - va) {
        return -1;
    }
    u64 at = va - e->lo;
    while (len) {
        u8 *p = page(pctx, at / PAGE);
        if (!p) {
            return -1;
        }
        u64 in = at % PAGE;
        u64 n = PAGE - in < len ? PAGE - in : len;
        tweak_memcpy(dst, p + in, n);
        dst += n;
        at += n;
        len -= n;
    }
    return 0;
}

static int img_put(const ElfExe *e, PePageFn page, void *pctx, u64 va, const u8 *src, u64 len) {
    if (va < e->lo || va >= e->hi || len > e->hi - va) {
        return -1;
    }
    u64 at = va - e->lo;
    while (len) {
        u8 *p = page(pctx, at / PAGE);
        if (!p) {
            return -1;
        }
        u64 in = at % PAGE;
        u64 n = PAGE - in < len ? PAGE - in : len;
        tweak_memcpy(p + in, src, n);
        src += n;
        at += n;
        len -= n;
    }
    return 0;
}

int elfexe_relocate(const ElfExe *e, u64 base, PePageFn page, void *pctx) {
    if (!e->pie || !e->dyn_vaddr) {
        return ELFEXE_OK; /* ET_EXEC, or a PIE with nothing to relocate */
    }
    u64 rela = 0, relasz = 0, relaent = 24;
    u64 jmprel = 0, pltrelsz = 0, pltrel = DT_RELA;
    for (u64 off = 0; off + 16 <= e->dyn_size; off += 16) {
        u8 d[16];
        if (img_get(e, page, pctx, e->dyn_vaddr + off, d, 16)) {
            return ELFEXE_E_RELOC;
        }
        i64 tag = (i64)rd64(d);
        u64 val = rd64(d + 8);
        if (tag == DT_NULL) {
            break;
        }
        switch (tag) {
        case DT_RELA:
            rela = val;
            break;
        case DT_RELASZ:
            relasz = val;
            break;
        case DT_RELAENT:
            relaent = val;
            break;
        case DT_JMPREL:
            jmprel = val;
            break;
        case DT_PLTRELSZ:
            pltrelsz = val;
            break;
        case DT_PLTREL:
            pltrel = val;
            break;
        case DT_NEEDED:
        case DT_REL:
        case DT_RELR:
            return ELFEXE_E_DYNAMIC;
        case DT_RELSZ:
            if (val) {
                return ELFEXE_E_DYNAMIC;
            }
            break;
        default:
            break;
        }
    }
    /*
     * A PLT table is only accepted empty in effect: every entry R_X86_64_NONE.
     * The linker leaves such entries behind in a static PIE when it relaxes a
     * call it had already given a PLT slot, such as __tls_get_addr in the
     * compiler's C++ runtime. A PLT entry that needs a symbol needs a dynamic
     * linker, which TweakKernel does not have.
     */
    if (jmprel || pltrelsz) {
        if (pltrel != DT_RELA || pltrelsz % 24 || jmprel < e->lo || jmprel >= e->hi ||
            pltrelsz > e->hi - jmprel) {
            return ELFEXE_E_RELOC;
        }
        for (u64 off = 0; off < pltrelsz; off += 24) {
            u8 r[24];
            if (img_get(e, page, pctx, jmprel + off, r, 24)) {
                return ELFEXE_E_RELOC;
            }
            if ((u32)rd64(r + 8) != R_X86_64_NONE) {
                return ELFEXE_E_DYNAMIC;
            }
        }
    }
    if (relasz == 0) {
        return ELFEXE_OK;
    }
    if (relaent != 24 || relasz % 24 || rela < e->lo || rela >= e->hi || relasz > e->hi - rela) {
        return ELFEXE_E_RELOC;
    }
    u64 delta = base - e->lo;
    for (u64 off = 0; off < relasz; off += 24) {
        u8 r[24];
        if (img_get(e, page, pctx, rela + off, r, 24)) {
            return ELFEXE_E_RELOC;
        }
        u64 where = rd64(r);
        u32 type = (u32)rd64(r + 8);
        u64 addend = rd64(r + 16);
        if (type == R_X86_64_NONE) {
            continue;
        }
        if (type != R_X86_64_RELATIVE) {
            return ELFEXE_E_RELOC;
        }
        u64 v = addend + delta;
        u8 w[8];
        for (int b = 0; b < 8; b++) {
            w[b] = (u8)(v >> (8 * b));
        }
        if (img_put(e, page, pctx, where, w, 8)) {
            return ELFEXE_E_RELOC;
        }
    }
    return ELFEXE_OK;
}

u32 elfexe_page_prot(const ElfExe *e, u64 index) {
    u64 va = e->lo + index * PAGE;
    for (u32 k = 0; k < e->nseg; k++) {
        const ElfExeSeg *s = &e->seg[k];
        u64 lo = s->vaddr & ~(PAGE - 1);
        u64 hi = (s->vaddr + s->memsz + PAGE - 1) & ~(PAGE - 1);
        if (va >= lo && va < hi) {
            return s->prot;
        }
    }
    return 0;
}

const char *elfexe_strerror(int err) {
    switch (err) {
    case ELFEXE_OK:
        return "ok";
    case ELFEXE_E_FORMAT:
        return "malformed ELF";
    case ELFEXE_E_MACHINE:
        return "wrong machine";
    case ELFEXE_E_POLICY:
        return "segment policy";
    case ELFEXE_E_DYNAMIC:
        return "dynamic linking";
    case ELFEXE_E_IO:
        return "read failed";
    case ELFEXE_E_RELOC:
        return "relocation failed";
    default:
        return "unknown";
    }
}

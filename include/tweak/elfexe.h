#pragma once

#include "tweak/pe.h"

/* Native executables from files (M8): static ELF64 for x86-64, either
 * ET_EXEC at fixed addresses or a static PIE (ET_DYN with only
 * R_X86_64_RELATIVE relocations, the default output for Rust's
 * x86_64-unknown-none). Pure code over the same read/page callbacks as the
 * PE loader; pages are indexed from the page-aligned lowest PT_LOAD
 * address. An interpreter (PT_INTERP) is recognized and rejected: dynamic
 * linking is a later milestone. A PLT table is accepted
 * only when every entry is R_X86_64_NONE (0.16.6). PT_TLS is accepted when
 * its image lies inside a loaded segment (0.16.6); the program's C library
 * sets up thread-local storage from it, the kernel only validates it. */

#define ELFEXE_SEGMENTS 16u
#define ELFEXE_SPAN_MAX (256ULL << 20)

enum {
    ELFEXE_OK = 0,
    ELFEXE_E_FORMAT = -1, /* not ELF64 / malformed */
    ELFEXE_E_MACHINE = -2,/* another machine or class: NOTSUP */
    ELFEXE_E_POLICY = -3, /* W+X, overlapping or misaligned segments */
    ELFEXE_E_DYNAMIC = -4,/* interpreter, DT_NEEDED or a PLT entry needing a symbol: NOTSUP */
    ELFEXE_E_IO = -5,
    ELFEXE_E_RELOC = -6,
};

typedef struct {
    u64 vaddr;  /* link address */
    u64 memsz;
    u64 filesz;
    u64 offset;
    u32 prot;   /* TWEAK_PROT_* */
} ElfExeSeg;

typedef struct {
    int pie;          /* ET_DYN: relocated to the chosen base */
    u64 lo, hi;       /* page-aligned span of all PT_LOAD at link addresses */
    u64 entry;        /* link address */
    u64 dyn_vaddr;    /* PT_DYNAMIC (PIE only), 0 if none */
    u64 dyn_size;
    u32 nseg;
    ElfExeSeg seg[ELFEXE_SEGMENTS];
    u64 phoff;       /* file offset of the program header table */
    u16 phnum;
    u16 phentsize;
    u8 linux_abi;    /* Linux personality: OSABI, GNU ABI note, PT_INTERP, or ET_EXEC */
    u8 has_interp;   /* PT_INTERP present (still rejected; dynamic linking is later) */
    u8 pad[6];
    const char *error;
} ElfExe;

int elfexe_parse(const u8 *hdr, u64 hdr_len, u64 file_size, ElfExe *out);
int elfexe_load(const ElfExe *e, PeReadFn read, void *rctx, PePageFn page, void *pctx);
/* Applies RELATIVE relocations for a load whose lowest page is at base. */
int elfexe_relocate(const ElfExe *e, u64 base, PePageFn page, void *pctx);
u32 elfexe_page_prot(const ElfExe *e, u64 index);
const char *elfexe_strerror(int err);

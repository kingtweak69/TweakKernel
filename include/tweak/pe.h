#pragma once

#include "tweak/types.h"

/* PE32+ (x86-64 Windows) image parsing, layout and base relocation (M7).
 *
 * Pure code: no allocation, no paging, no syscalls. The kernel feeds it a
 * read callback over a file and a page callback over the frames that will
 * hold the laid-out image; the host suite feeds it byte arrays. Everything a
 * PE header claims is untrusted: every RVA, size, offset and count is bounds
 * checked against the file and against SizeOfImage before it is used.
 *
 * Policy enforced here (documented in docs/SYSCALLS.md, M7):
 *   - machine AMD64 and optional-header magic PE32+ only; PE32 (32-bit) is
 *     rejected with its own error so callers can say why;
 *   - SectionAlignment >= 4 KiB, so every section starts on a page and gets
 *     its own page protection;
 *   - no section may be both writable and executable (the kernel's W^X rule
 *     applies to Windows images too);
 *   - imports, TLS callbacks, delay-load and .NET metadata are recorded, not
 *     processed: resolving them is the user-mode loader's job, as on NT.
 */

#define PE_MAX_SECTIONS 96u
#define PE_IMAGE_MAX (256ULL << 20)

/* Data directory indexes recorded in PeImage.dir. */
#define PE_DIR_EXPORT 0u
#define PE_DIR_IMPORT 1u
#define PE_DIR_RESOURCE 2u
#define PE_DIR_EXCEPTION 3u
#define PE_DIR_BASERELOC 5u
#define PE_DIR_TLS 9u
#define PE_DIR_IAT 12u
#define PE_DIR_DELAY_IMPORT 13u
#define PE_DIR_CLR 14u
#define PE_DIRS 16u

/* Characteristics / DllCharacteristics bits we look at. */
#define PE_FILE_RELOCS_STRIPPED 0x0001u
#define PE_FILE_EXECUTABLE 0x0002u
#define PE_FILE_DLL 0x2000u
#define PE_DLL_DYNAMIC_BASE 0x0040u

/* Errors. PE_E_32BIT is distinct so the caller can report "32-bit". */
enum {
    PE_OK = 0,
    PE_E_FORMAT = -1,  /* not a PE / malformed headers */
    PE_E_32BIT = -2,   /* a valid PE32 (x86) image: unsupported, not malformed */
    PE_E_MACHINE = -3, /* PE32+ for another machine (ARM64, ...) */
    PE_E_LIMIT = -4,   /* too many sections, image too large */
    PE_E_POLICY = -5,  /* W+X section, sub-page alignment, ... */
    PE_E_IO = -6,      /* the read callback failed */
    PE_E_RELOC = -7,   /* relocation needed but impossible or malformed */
};

typedef struct {
    u32 rva;      /* page aligned */
    u32 vsize;    /* page-rounded mapped size */
    u32 raw_off;  /* file offset of the initialized bytes */
    u32 raw_size; /* bytes copied from the file (<= vsize) */
    u32 prot;     /* TWEAK_PROT_* */
    u32 flags;    /* raw IMAGE_SCN_* characteristics */
    char name[9];
} PeSection;

typedef struct {
    u32 rva;
    u32 size;
} PeDir;

typedef struct {
    u64 image_base;
    u64 size_of_image; /* page-rounded */
    u64 stack_reserve;
    u64 stack_commit;
    u32 entry_rva;     /* 0: no entry point (allowed for DLLs) */
    u32 headers_size;  /* SizeOfHeaders */
    u32 section_align;
    u32 file_align;
    u16 subsystem;
    u16 characteristics;
    u16 dll_characteristics;
    u16 nsect;
    PeDir dir[PE_DIRS];
    PeSection sect[PE_MAX_SECTIONS];
    const char *error;
} PeImage;

/* Reads len bytes at file offset off into dst. Returns 0 on success. */
typedef int (*PeReadFn)(void *ctx, u64 off, void *dst, u64 len);
/* Returns a pointer to the 4 KiB page `index` of the laid-out image, or 0. */
typedef u8 *(*PePageFn)(void *ctx, u64 index);

/* Parses and validates the headers. hdr holds the first hdr_len bytes of the
 * file (at least SizeOfHeaders, or the whole file if shorter); file_size is
 * the total file size. */
int pe_parse(const u8 *hdr, u64 hdr_len, u64 file_size, PeImage *out);

/* Copies headers and section contents into zeroed pages. */
int pe_load(const PeImage *pe, PeReadFn read, void *rctx, PePageFn page, void *pctx);

/* Applies base relocations for a load at new_base. A zero delta is a no-op.
 * Fails if the image has no relocation data or a block is malformed. */
int pe_relocate(const PeImage *pe, u64 new_base, PePageFn page, void *pctx);

/* TWEAK_PROT_* for image page `index`: headers are READ; section pages carry
 * the section protection; gaps return 0 and are left unmapped. */
u32 pe_page_prot(const PeImage *pe, u64 index);

/* Whether the image can be loaded somewhere other than its preferred base. */
int pe_relocatable(const PeImage *pe);

const char *pe_strerror(int err);

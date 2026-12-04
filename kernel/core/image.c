#include "tweak/image.h"

#include "tweak/arch.h"
#include "tweak/console.h"
#include "tweak/heap.h"
#include "tweak/string.h"
#include "tweak/syscall.h"

#define HEADER_READ (64ULL << 10)

typedef struct {
    KFile *file;
    int err;
} FileCtx;

static int read_file(void *ctx, u64 off, void *dst, u64 len) {
    FileCtx *c = ctx;
    i64 got = file_read_kernel(c->file, off, dst, len);
    if (got < 0 || (u64)got != len) {
        c->err = got < 0 ? (int)got : -TWEAK_ERR_INVAL;
        return -1;
    }
    return 0;
}

static u8 *section_page(void *ctx, u64 index) {
    Section *s = ctx;
    return index < s->pages ? arch_page_pointer(s->frames[index], 1) : 0;
}

Section *image_create(KFile *f, int *err) {
    u64 hlen = f->size < HEADER_READ ? f->size : HEADER_READ;
    if (hlen < 0x40) {
        *err = -TWEAK_ERR_INVAL;
        return 0;
    }
    u8 *hdr = kmalloc(hlen);
    PeImage *pe = kmalloc(sizeof(PeImage));
    if (!hdr || !pe) {
        kfree(hdr);
        kfree(pe);
        *err = -TWEAK_ERR_NOMEM;
        return 0;
    }
    FileCtx fc = {f, 0};
    if (read_file(&fc, 0, hdr, hlen) != 0) {
        kfree(hdr);
        kfree(pe);
        *err = fc.err;
        return 0;
    }
    int rc = pe_parse(hdr, hlen, f->size, pe);
    if (rc != PE_OK) {
        kfree(hdr);
        klog("image: rejected (%s: %s)\n", pe_strerror(rc), pe->error ? pe->error : "?");
        kfree(pe);
        *err = (rc == PE_E_32BIT || rc == PE_E_MACHINE) ? -TWEAK_ERR_NOTSUP : -TWEAK_ERR_INVAL;
        return 0;
    }
    /* 0.21: a TweakFS file already laid out by a live image section (another
     * process runs it) is not read again; the same header bytes confirm it is
     * the same file. */
    const u32 ino = f->backend == FILE_TFS ? f->ino : 0;
    u64 same = pe->headers_size < hlen ? pe->headers_size : hlen;
    Section *s = section_find_image(f->volume, ino, f->size, hdr, same);
    kfree(hdr);
    if (s) {
        kfree(pe);
        *err = 0;
        return s;
    }
    s = section_create_pe(pe, err);
    if (!s) {
        kfree(pe);
        if (*err == -TWEAK_ERR_INVAL) {
            *err = -TWEAK_ERR_NOMEM;
        }
        return 0;
    }
    rc = pe_load(pe, read_file, &fc, section_page, s);
    if (rc != PE_OK) {
        kobj_unref(&s->obj); /* frees the frames and pe */
        *err = fc.err ? fc.err : -TWEAK_ERR_IO;
        return 0;
    }
    s->src_volume = f->volume;
    s->src_ino = ino;
    s->src_size = f->size;
    *err = 0;
    return s;
}

void image_info(const Section *s, TweakImageInfo *out) {
    const PeImage *pe = s->pe;
    tweak_memset(out, 0, sizeof(*out));
    out->size = sizeof(*out);
    out->version = TWEAK_IMAGE_VERSION;
    out->image_base = pe->image_base;
    out->image_size = pe->size_of_image;
    out->stack_reserve = pe->stack_reserve;
    out->stack_commit = pe->stack_commit;
    out->entry_rva = pe->entry_rva;
    out->subsystem = pe->subsystem;
    out->sections = pe->nsect;
    out->characteristics = pe->characteristics;
    out->dll_characteristics = pe->dll_characteristics;
    out->flags = ((pe->characteristics & PE_FILE_DLL) ? TWEAK_IMAGE_DLL : 0) |
                 (pe_relocatable(pe) ? TWEAK_IMAGE_RELOCATABLE : 0) |
                 (pe->dir[PE_DIR_IMPORT].size ? TWEAK_IMAGE_IMPORTS : 0) |
                 (pe->dir[PE_DIR_TLS].size ? TWEAK_IMAGE_TLS : 0) |
                 (pe->dir[PE_DIR_CLR].size ? TWEAK_IMAGE_CLR : 0) |
                 (pe->dir[PE_DIR_DELAY_IMPORT].size ? TWEAK_IMAGE_DELAY_IMPORTS : 0);
}

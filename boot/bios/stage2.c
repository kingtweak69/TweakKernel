/* TweakBoot stage 2, protected-mode part (32-bit C).
 *
 * Builds exactly what the UEFI loader builds, from BIOS sources:
 *   - the kernel's PT_LOAD segments copied to their physical addresses
 *     from the image entry.S staged at KSTAGE;
 *   - page tables: the first 4 GiB identity-mapped with 2 MiB pages and
 *     the kernel image mapped at its higher-half addresses with 4 KiB
 *     pages (writable only where the segment is);
 *   - a TweakHandoff: the E820 map as PhysRegions, reserves for the
 *     kernel, page tables, the handoff and the framebuffer, the VESA
 *     framebuffer, the RSDP found by scanning the EBDA and the BIOS area.
 * Then enter_long() switches to 64-bit mode and calls the kernel entry
 * with the handoff, as efi_main() does after ExitBootServices.
 */

#include "tweak/bootinfo.h"
#include "tweak/elf.h"
#include "tweak/layout.h"
#include "tweak/version.h"

#define KSTAGE 0x1000000u
/* Loader allocations (page tables, handoff) live between 1 and 2 MiB,
 * below the kernel's physical load address. */
#define ARENA_BASE 0x100000u
#define ARENA_END 0x200000u

typedef struct {
    u64 base;
    u64 length;
    u32 type;
    u32 acpi;
} E820Entry;

/* Filled by entry.S (offsets must match its BI_* constants). */
typedef struct {
    u32 drive;
    u32 e820_count;
    u32 vbe_ok;
    u32 fb_base;
    u32 fb_pitch;
    u32 fb_width;
    u32 fb_height;
    u32 fb_bpp;
    u8 red_pos;
    u8 green_pos;
    u8 blue_pos;
    u8 pad;
    u32 kernel_bytes;
    E820Entry e820[128];
} BiosInfo;

_Static_assert(__builtin_offsetof(BiosInfo, kernel_bytes) == 36, "BI_KERNEL_BYTES");
_Static_assert(__builtin_offsetof(BiosInfo, e820) == 40, "BI_E820");
_Static_assert(sizeof(E820Entry) == 24, "E820 entry");
/* The handoff is read by 64-bit code: same layout in both modes. */
_Static_assert(__builtin_offsetof(TweakHandoff, rsdp_phys) == 56, "handoff rsdp");
_Static_assert(__builtin_offsetof(TweakHandoff, fb) == 144, "handoff fb");
_Static_assert(__builtin_offsetof(TweakHandoff, mem) == 176, "handoff mem");
_Static_assert(__builtin_offsetof(TweakHandoff, reserve) == 176 + 128 * 24, "handoff reserve");
_Static_assert(__builtin_offsetof(TweakHandoff, segments) == 176 + 128 * 24 + 48 * 24, "handoff segments");
_Static_assert(sizeof(TweakHandoff) == 176 + 128 * 24 + 48 * 24 + 8 * 32, "handoff size");

void enter_long(u32 pml4, u32 handoff, u32 entry_lo, u32 entry_hi) __attribute__((noreturn));

/* ---- small runtime ------------------------------------------------------ */

void *memset(void *d, int c, size_t n) {
    u8 *p = d;
    while (n--) {
        *p++ = (u8)c;
    }
    return d;
}

void *memcpy(void *d, const void *s, size_t n) {
    u8 *p = d;
    const u8 *q = s;
    while (n--) {
        *p++ = *q++;
    }
    return d;
}

static inline void outb(u16 port, u8 v) {
    __asm__ volatile("outb %0, %1" ::"a"(v), "Nd"(port));
}

static inline u8 inb(u16 port) {
    u8 v;
    __asm__ volatile("inb %1, %0" : "=a"(v) : "Nd"(port));
    return v;
}

static void putc(char c) {
    while ((inb(0x3FD) & 0x20) == 0) {
    }
    outb(0x3F8, (u8)c);
    outb(0xE9, (u8)c); /* QEMU debugcon, like the UEFI loader */
}

static void puts(const char *s) {
    for (; *s; s++) {
        if (*s == '\n') {
            putc('\r');
        }
        putc(*s);
    }
}

static void hex64(u64 v) {
    puts("0x");
    for (int i = 60; i >= 0; i -= 4) {
        putc("0123456789abcdef"[(v >> i) & 0xF]);
    }
}

static void fail(const char *why) __attribute__((noreturn));
static void fail(const char *why) {
    puts("tweakboot: ");
    puts(why);
    puts("\n");
    for (;;) {
        __asm__ volatile("cli; hlt");
    }
}

/* ---- arena ---------------------------------------------------------------- */

static u32 g_arena = ARENA_BASE;

static void *alloc_pages(u32 n) {
    u32 at = g_arena;
    if (at + n * 4096u > ARENA_END) {
        fail("loader arena full");
    }
    g_arena += n * 4096u;
    memset((void *)at, 0, n * 4096u);
    return (void *)at;
}

/* ---- page tables (same shape as boot/uefi/boot.c) ------------------------- */

typedef struct {
    u64 *pml4;
    u32 pages[64];
    u32 count;
} BootPt;

static u64 *pt_new(BootPt *pt) {
    if (pt->count >= 64) {
        fail("page-table budget");
    }
    u64 *page = alloc_pages(1);
    pt->pages[pt->count++] = (u32)page;
    return page;
}

static u64 *pt_next(BootPt *pt, u64 *entry) {
    if ((*entry & 1ULL) == 0) {
        u64 *child = pt_new(pt);
        *entry = (u64)(u32)child | 3ULL;
    } else if (*entry & (1ULL << 7)) {
        fail("refusing to split a huge page");
    }
    return (u64 *)(u32)(*entry & ~0xFFFULL);
}

static void map4k(BootPt *pt, u64 virt, u64 phys, u64 flags) {
    u64 *pdpt = pt_next(pt, &pt->pml4[(virt >> 39) & 0x1FF]);
    u64 *pd = pt_next(pt, &pdpt[(virt >> 30) & 0x1FF]);
    u64 *table = pt_next(pt, &pd[(virt >> 21) & 0x1FF]);
    table[(virt >> 12) & 0x1FF] = (phys & ~0xFFFULL) | flags | 1ULL;
}

static void map2m(BootPt *pt, u64 virt, u64 phys, u64 flags) {
    u64 *pdpt = pt_next(pt, &pt->pml4[(virt >> 39) & 0x1FF]);
    u64 *pd = pt_next(pt, &pdpt[(virt >> 30) & 0x1FF]);
    pd[(virt >> 21) & 0x1FF] = (phys & ~((1ULL << 21) - 1)) | flags | 1ULL | (1ULL << 7);
}

/* ---- ELF ------------------------------------------------------------------- */

typedef struct {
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
} __attribute__((packed)) Ehdr;

typedef struct {
    u32 type;
    u32 flags;
    u64 offset;
    u64 vaddr;
    u64 paddr;
    u64 filesz;
    u64 memsz;
    u64 align;
} __attribute__((packed)) Phdr;

typedef struct {
    u64 entry;
    u64 phys_lo;
    u64 phys_hi;
    u32 count;
    LoadedSegment seg[TWEAK_MAX_SEGMENTS];
} Loaded;

static void load_elf(const u8 *img, u32 size, Loaded *out) {
    const Ehdr *eh = (const Ehdr *)img;
    if (size < sizeof(Ehdr) || img[0] != 0x7F || img[1] != 'E' || img[2] != 'L' || img[3] != 'F') {
        fail("kernel: not an ELF file");
    }
    if (img[4] != 2 || img[5] != 1 || eh->machine != 0x3E || eh->type != 2) {
        fail("kernel: not an x86-64 ELF executable");
    }
    if (eh->phoff + (u64)eh->phnum * sizeof(Phdr) > size || eh->phentsize != sizeof(Phdr)) {
        fail("kernel: bad program headers");
    }
    memset(out, 0, sizeof(*out));
    out->entry = eh->entry;
    out->phys_lo = ~0ULL;
    for (u32 i = 0; i < eh->phnum; i++) {
        const Phdr *ph = (const Phdr *)(img + eh->phoff + i * sizeof(Phdr));
        if (ph->type != 1 || ph->memsz == 0) {
            continue;
        }
        if (out->count >= TWEAK_MAX_SEGMENTS) {
            fail("kernel: too many segments");
        }
        if (ph->filesz > ph->memsz || ph->offset + ph->filesz > size) {
            fail("kernel: segment outside the file");
        }
        u64 end = ph->paddr + ph->memsz;
        if (ph->paddr < ARENA_END || end > KSTAGE) {
            fail("kernel: segment overlaps the loader");
        }
        memcpy((void *)(u32)ph->paddr, img + ph->offset, (u32)ph->filesz);
        memset((void *)(u32)(ph->paddr + ph->filesz), 0, (u32)(ph->memsz - ph->filesz));
        LoadedSegment *s = &out->seg[out->count++];
        s->vaddr = ph->vaddr;
        s->paddr = ph->paddr;
        s->memsz = ph->memsz;
        s->flags = ph->flags;
        u64 lo = ph->paddr & ~0xFFFULL;
        u64 hi = (end + 0xFFF) & ~0xFFFULL;
        if (lo < out->phys_lo) {
            out->phys_lo = lo;
        }
        if (hi > out->phys_hi) {
            out->phys_hi = hi;
        }
    }
    if (out->count == 0) {
        fail("kernel: no loadable segments");
    }
}

/* ---- ACPI ------------------------------------------------------------------ */

static int rsdp_at(u32 a) {
    const u8 *p = (const u8 *)a;
    static const char sig[8] = {'R', 'S', 'D', ' ', 'P', 'T', 'R', ' '};
    for (int i = 0; i < 8; i++) {
        if (p[i] != (u8)sig[i]) {
            return 0;
        }
    }
    u8 sum = 0;
    for (int i = 0; i < 20; i++) {
        sum += p[i];
    }
    return sum == 0;
}

/* ACPI §5.2.5.1: the first KiB of the EBDA, then 0xE0000-0xFFFFF, on
 * 16-byte boundaries. */
static u64 find_rsdp(void) {
    /* The BIOS data area's EBDA segment at 0x40E. GCC assumes nothing
     * lives near address zero; the empty asm hides the constant. */
    u32 bda = 0x40E;
    __asm__("" : "+r"(bda));
    u32 ebda = (u32)(*(const volatile u16 *)bda) << 4;
    if (ebda >= 0x80000 && ebda < 0xA0000) {
        for (u32 a = ebda; a < ebda + 1024; a += 16) {
            if (rsdp_at(a)) {
                return a;
            }
        }
    }
    for (u32 a = 0xE0000; a < 0x100000; a += 16) {
        if (rsdp_at(a)) {
            return a;
        }
    }
    return 0;
}

/* ---- handoff --------------------------------------------------------------- */

static void reserve(TweakHandoff *h, u64 base, u64 length, u32 tag) {
    if (length == 0) {
        return;
    }
    if (h->reserve_count >= TWEAK_MAX_RESERVES) {
        fail("too many reserves");
    }
    PhysReserve *r = &h->reserve[h->reserve_count++];
    r->base = base;
    r->length = length;
    r->tag = tag;
}

static u32 e820_kind(u32 type) {
    switch (type) {
    case 1:
        return TWEAK_MEM_USABLE;
    case 3:
        return TWEAK_MEM_ACPI_RECLAIM;
    case 4:
        return TWEAK_MEM_ACPI_NVS;
    case 5:
        return TWEAK_MEM_UNUSABLE;
    default:
        return TWEAK_MEM_RESERVED;
    }
}

static void memory_map(TweakHandoff *h, const BiosInfo *bi) {
    u32 n = 0;
    for (u32 i = 0; i < bi->e820_count && n < TWEAK_MAX_MEM_REGIONS; i++) {
        const E820Entry *e = &bi->e820[i];
        if (e->length == 0 || (e->acpi & 1) == 0) {
            continue; /* ACPI 3: entries without the "valid" bit are ignored */
        }
        PhysRegion *r = &h->mem[n++];
        r->base = e->base;
        r->length = e->length;
        r->kind = e820_kind(e->type);
        r->efi_type = 0;
    }
    /* Sorted by base, as the UEFI path produces. */
    for (u32 i = 1; i < n; i++) {
        PhysRegion x = h->mem[i];
        u32 j = i;
        while (j > 0 && h->mem[j - 1].base > x.base) {
            h->mem[j] = h->mem[j - 1];
            j--;
        }
        h->mem[j] = x;
    }
    h->mem_count = n;
}

static FbInfo framebuffer(const BiosInfo *bi) {
    FbInfo fb;
    memset(&fb, 0, sizeof(fb));
    fb.format = TWEAK_FB_NONE;
    if (!bi->vbe_ok || bi->fb_base == 0 || bi->fb_bpp != 32) {
        return fb;
    }
    fb.base = bi->fb_base;
    fb.width = bi->fb_width;
    fb.height = bi->fb_height;
    fb.pixels_per_scanline = bi->fb_pitch / 4;
    fb.size = (u64)bi->fb_pitch * bi->fb_height;
    /* GOP's enum: RGB means bytes R,G,B,X; BGR means B,G,R,X. A 32-bit
     * little-endian pixel with red at bit 16 has bytes B,G,R,X. */
    if (bi->red_pos == 16 && bi->green_pos == 8 && bi->blue_pos == 0) {
        fb.format = TWEAK_FB_BGR;
    } else if (bi->red_pos == 0 && bi->green_pos == 8 && bi->blue_pos == 16) {
        fb.format = TWEAK_FB_RGB;
    } else {
        fb.format = TWEAK_FB_BITMASK;
    }
    return fb;
}

void stage2_main(BiosInfo *bi) __attribute__((noreturn));
void stage2_main(BiosInfo *bi) {
    puts("tweakboot: ");
    puts(TWEAK_KERNEL_NAME);
    puts(" BIOS loader ");
    puts(TWEAK_KERNEL_VERSION);
    puts("\n");

    Loaded k;
    load_elf((const u8 *)KSTAGE, bi->kernel_bytes, &k);
    puts("tweakboot: kernel entry ");
    hex64(k.entry);
    puts(" phys ");
    hex64(k.phys_lo);
    puts("-");
    hex64(k.phys_hi);
    puts("\n");

    BootPt pt;
    memset(&pt, 0, sizeof(pt));
    pt.pml4 = pt_new(&pt);
    for (u64 phys = 0; phys < TWEAK_IDENT_LIMIT; phys += (2ULL << 20)) {
        map2m(&pt, phys, phys, 2ULL);
    }
    for (u32 i = 0; i < k.count; i++) {
        const LoadedSegment *s = &k.seg[i];
        u64 flags = (s->flags & TWEAK_PF_W) ? 2ULL : 0ULL;
        u64 bytes = (s->memsz + 0xFFF) & ~0xFFFULL;
        for (u64 off = 0; off < bytes; off += 0x1000) {
            map4k(&pt, s->vaddr + off, s->paddr + off, flags);
        }
    }

    FbInfo fb = framebuffer(bi);
    if (fb.base) {
        puts("tweakboot: framebuffer ");
        hex64(fb.base);
        puts("\n");
    } else {
        puts("tweakboot: no framebuffer\n");
    }

    u32 handoff_pages = (sizeof(TweakHandoff) + 4095) / 4096;
    TweakHandoff *h = alloc_pages(handoff_pages);
    h->magic = TWEAK_HANDOFF_MAGIC;
    h->version = TWEAK_HANDOFF_VERSION;
    h->pml4_phys = (u32)pt.pml4;
    h->kernel_entry = k.entry;
    h->kernel_phys_lo = k.phys_lo;
    h->kernel_phys_hi = k.phys_hi;
    h->hhdm_base = TWEAK_HHDM_BASE;
    h->rsdp_phys = find_rsdp();
    h->firmware_revision = 0;
    memcpy(h->firmware_vendor, "PC BIOS (legacy boot)", 22);
    h->fb = fb;
    h->segment_count = k.count;
    for (u32 i = 0; i < k.count; i++) {
        h->segments[i] = k.seg[i];
    }
    memory_map(h, bi);
    reserve(h, k.phys_lo, k.phys_hi - k.phys_lo, TWEAK_RESERVE_KERNEL);
    for (u32 i = 0; i < pt.count; i++) {
        reserve(h, pt.pages[i], 4096, TWEAK_RESERVE_PAGETABLE);
    }
    reserve(h, (u32)h, (u64)handoff_pages * 4096, TWEAK_RESERVE_HANDOFF);
    if (fb.base) {
        reserve(h, fb.base, fb.size ? fb.size : 4096, TWEAK_RESERVE_FRAMEBUFFER);
    }
    if (h->rsdp_phys) {
        puts("tweakboot: rsdp ");
        hex64(h->rsdp_phys);
        puts("\n");
    }

    puts("tweakboot: jump\n");
    enter_long((u32)pt.pml4, (u32)h, (u32)k.entry, (u32)(k.entry >> 32));
}

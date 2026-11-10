/* TweakOS BIOS loader, long-mode half. stage2.S has read the memory map
 * (E820), the kernel ELF file (at KERNEL_FILE) and set a VESA mode; this
 * loads the kernel and hands over exactly as the UEFI loader does
 * (boot/uefi/boot.c): the same page tables (the first 4 GiB identity-mapped
 * with 2 MiB pages, the kernel's segments with 4 KiB pages) and the same
 * TweakHandoff. The kernel cannot tell the two apart except by
 * firmware_vendor.
 *
 * Memory: the loader's page tables and handoff come from a bump allocator
 * at [16 MiB, 32 MiB), reserved in the handoff; the kernel file at 32 MiB
 * is not reserved (the kernel's segments are copied out of it). The first
 * MiB is reported as reserved: the BIOS's data and this loader live there. */

#include "tweak/bootinfo.h"
#include "tweak/elf.h"
#include "tweak/layout.h"
#include "tweak/string.h"
#include "tweak/version.h"

#define KERNEL_FILE 0x2000000ull
#define BUMP_BASE 0x1000000ull
#define BUMP_END 0x2000000ull

typedef struct {
    u64 base, length;
    u32 type, attr;
} __attribute__((packed)) E820;

extern u64 stage2_kernel_bytes;
extern u32 boot_drive, e820_count, vbe_ok;
extern E820 e820_buf[128];
extern u8 vbe_info[512], vbe_mode_info[256];

static void outb(u16 port, u8 v) {
    __asm__ volatile("outb %0, %1" ::"a"(v), "Nd"(port));
}
static u8 inb(u16 port) {
    u8 v;
    __asm__ volatile("inb %1, %0" : "=a"(v) : "Nd"(port));
    return v;
}

static int g_serial;

static void serial_init(void) {
    outb(0x3F8 + 7, 0xA5);
    if (inb(0x3F8 + 7) != 0xA5) {
        return;
    }
    g_serial = 1;
    outb(0x3F8 + 1, 0x00);
    outb(0x3F8 + 3, 0x80);
    outb(0x3F8 + 0, 0x03);
    outb(0x3F8 + 1, 0x00);
    outb(0x3F8 + 3, 0x03);
    outb(0x3F8 + 2, 0xC7);
    outb(0x3F8 + 4, 0x0B);
}

static void putc_(char c) {
    if (g_serial) {
        for (u32 i = 0; i < 100000 && (inb(0x3F8 + 5) & 0x20) == 0; i++) {
        }
        outb(0x3F8, (u8)c);
    }
    outb(0xE9, (u8)c);
}

static void blog(const char *s) {
    while (*s) {
        if (*s == '\n') {
            putc_('\r');
        }
        putc_(*s++);
    }
}

static void hex64(u64 v) {
    static const char d[] = "0123456789abcdef";
    char out[19];
    out[0] = '0';
    out[1] = 'x';
    for (int i = 0; i < 16; i++) {
        out[2 + i] = d[(v >> (60 - 4 * i)) & 0xF];
    }
    out[18] = 0;
    blog(out);
}

static void halt(void) {
    for (;;) {
        __asm__ volatile("cli; hlt");
    }
}

static void fail(const char *msg) {
    blog("tweakboot: FAIL ");
    blog(msg);
    blog("\n");
    halt();
}

/* ---- memory ---- */
static u64 g_bump = BUMP_BASE;
static PhysRegion g_mem[TWEAK_MAX_MEM_REGIONS];
static u32 g_mem_count;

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

static void add_region(u64 base, u64 len, u32 kind, u32 type) {
    if (len == 0 || g_mem_count >= TWEAK_MAX_MEM_REGIONS) {
        return;
    }
    PhysRegion *r = &g_mem[g_mem_count++];
    r->base = base;
    r->length = len;
    r->kind = kind;
    r->efi_type = type; /* the E820 type, for the log */
}

/* E820 to the handoff's regions, sorted, with usable RAM below 1 MiB and
 * any usable part overlapping a reserved entry taken out. */
static void build_memory_map(void) {
    for (u32 i = 0; i < e820_count && i < 128; i++) {
        E820 e = e820_buf[i];
        if ((e.attr & 1) == 0 || e.length == 0) {
            continue;
        }
        u32 kind = e820_kind(e.type);
        u64 base = e.base, end = e.base + e.length;
        if (kind == TWEAK_MEM_USABLE) {
            /* Usable RAM: page-aligned inwards, and not below 1 MiB. */
            if (base < 0x100000) {
                if (end > 0x100000) {
                    add_region(base, 0x100000 - base, TWEAK_MEM_RESERVED, e.type);
                }
                base = 0x100000;
            }
            base = (base + 4095) & ~4095ull;
            end &= ~4095ull;
            if (end <= base) {
                continue;
            }
            /* Cut out any reserved entry overlapping it. */
            for (u32 j = 0; j < e820_count && j < 128; j++) {
                E820 r = e820_buf[j];
                if (r.type == 1 || r.length == 0) {
                    continue;
                }
                u64 rb = r.base & ~4095ull, re = (r.base + r.length + 4095) & ~4095ull;
                if (re <= base || rb >= end) {
                    continue;
                }
                if (rb <= base) {
                    base = re;
                } else {
                    end = rb; /* keep the lower part (rare; the upper is lost) */
                }
                if (end <= base) {
                    break;
                }
            }
            if (end > base) {
                add_region(base, end - base, kind, e.type);
            }
        } else {
            add_region(base, end - base, kind, e.type);
        }
    }
    /* Insertion sort by base. */
    for (u32 i = 1; i < g_mem_count; i++) {
        PhysRegion t = g_mem[i];
        u32 j = i;
        while (j > 0 && g_mem[j - 1].base > t.base) {
            g_mem[j] = g_mem[j - 1];
            j--;
        }
        g_mem[j] = t;
    }
}

static int usable(u64 base, u64 bytes) {
    for (u32 i = 0; i < g_mem_count; i++) {
        const PhysRegion *r = &g_mem[i];
        if (r->kind == TWEAK_MEM_USABLE && base >= r->base && base + bytes <= r->base + r->length) {
            return 1;
        }
    }
    return 0;
}

static void *alloc_pages(u64 pages) {
    u64 bytes = pages * 4096;
    if (g_bump + bytes > BUMP_END) {
        fail("loader memory (16-32 MiB) exhausted");
    }
    void *p = (void *)(uptr)g_bump;
    g_bump += bytes;
    tweak_memset(p, 0, bytes);
    return p;
}

/* The kernel's segments: below the bump area, in usable RAM. */
static int alloc_fixed(u64 phys, u64 bytes, void *ctx) {
    (void)ctx;
    if (phys + bytes > BUMP_BASE || !usable(phys & ~4095ull, (bytes + 4095) & ~4095ull)) {
        return -1;
    }
    return 0;
}

/* ---- page tables (as boot/uefi/boot.c) ---- */
typedef struct {
    u64 *pml4;
    u64 pages[64];
    u32 count;
} BootPt;

static u64 *pt_new(BootPt *pt) {
    if (pt->count >= 64) {
        fail("page-table budget");
    }
    u64 *page = alloc_pages(1);
    pt->pages[pt->count++] = (u64)(uptr)page;
    return page;
}

static u64 *pt_next(BootPt *pt, u64 *entry) {
    if ((*entry & 1ull) == 0) {
        u64 *child = pt_new(pt);
        *entry = (u64)(uptr)child | 3ull;
    } else if (*entry & (1ull << 7)) {
        fail("refusing to split a huge page");
    }
    return (u64 *)(uptr)(*entry & ~0xFFFull);
}

static void map4k(BootPt *pt, u64 virt, u64 phys, u64 flags) {
    u64 *pdpt = pt_next(pt, &pt->pml4[(virt >> 39) & 0x1FF]);
    u64 *pd = pt_next(pt, &pdpt[(virt >> 30) & 0x1FF]);
    u64 *table = pt_next(pt, &pd[(virt >> 21) & 0x1FF]);
    table[(virt >> 12) & 0x1FF] = (phys & ~0xFFFull) | flags | 1ull;
}

static void map2m(BootPt *pt, u64 virt, u64 phys, u64 flags) {
    u64 *pdpt = pt_next(pt, &pt->pml4[(virt >> 39) & 0x1FF]);
    u64 *pd = pt_next(pt, &pdpt[(virt >> 30) & 0x1FF]);
    pd[(virt >> 21) & 0x1FF] = (phys & ~((1ull << 21) - 1)) | flags | 1ull | (1ull << 7);
}

/* ---- framebuffer (VESA mode info block) ---- */
static u16 rd16(const u8 *p) {
    return (u16)(p[0] | (p[1] << 8));
}
static u32 rd32(const u8 *p) {
    return (u32)rd16(p) | ((u32)rd16(p + 2) << 16);
}

static FbInfo read_fb(void) {
    FbInfo fb;
    tweak_memset(&fb, 0, sizeof(fb));
    fb.format = TWEAK_FB_NONE;
    if (!vbe_ok) {
        return fb;
    }
    const u8 *m = vbe_mode_info;
    u32 pitch = rd16(m + 16);
    if (rd16(vbe_info + 4) >= 0x300 && rd16(m + 50)) {
        pitch = rd16(m + 50); /* VBE 3: linear-mode pitch */
    }
    fb.base = rd32(m + 40);
    fb.width = rd16(m + 18);
    fb.height = rd16(m + 20);
    fb.pixels_per_scanline = pitch / 4;
    fb.size = (u64)pitch * fb.height;
    u8 red_pos = m[32], blue_pos = m[36];
    if (red_pos == 16 && blue_pos == 0) {
        fb.format = TWEAK_FB_BGR; /* blue in the lowest byte */
    } else if (red_pos == 0 && blue_pos == 16) {
        fb.format = TWEAK_FB_RGB;
    } else {
        fb.format = TWEAK_FB_BITMASK;
    }
    return fb;
}

/* ---- ACPI: "RSD PTR " in the EBDA's first KiB or in 0xE0000-0xFFFFF ---- */
static int rsdp_at(u64 a) {
    const u8 *p = (const u8 *)(uptr)a;
    if (tweak_memcmp(p, "RSD PTR ", 8) != 0) {
        return 0;
    }
    u8 sum = 0;
    for (int i = 0; i < 20; i++) {
        sum = (u8)(sum + p[i]);
    }
    return sum == 0;
}

static u64 find_rsdp(void) {
    u16 seg;
    /* The BIOS data area's EBDA segment (at 0x40E; read with asm, as the
     * compiler rightly distrusts pointers near zero). */
    __asm__ volatile("movw 0x40E, %0" : "=r"(seg));
    u64 ebda = (u64)seg << 4;
    if (ebda >= 0x80000 && ebda < 0xA0000) {
        for (u64 a = ebda; a < ebda + 1024; a += 16) {
            if (rsdp_at(a)) {
                return a;
            }
        }
    }
    for (u64 a = 0xE0000; a < 0x100000; a += 16) {
        if (rsdp_at(a)) {
            return a;
        }
    }
    return 0;
}

static int add_reserve(TweakHandoff *h, u64 base, u64 length, u32 tag) {
    if (length == 0) {
        return 0;
    }
    if (h->reserve_count >= TWEAK_MAX_RESERVES) {
        return -1;
    }
    PhysReserve *r = &h->reserve[h->reserve_count++];
    r->base = base;
    r->length = length;
    r->tag = tag;
    return 0;
}

void bios_main(void) {
    serial_init();
    blog("tweakboot: ");
    blog(TWEAK_KERNEL_NAME);
    blog(" BIOS loader ");
    blog(TWEAK_KERNEL_VERSION);
    blog("\n");
    build_memory_map();
    if (!usable(BUMP_BASE, BUMP_END - BUMP_BASE) || !usable(KERNEL_FILE, (stage2_kernel_bytes + 4095) & ~4095ull)) {
        fail("needs usable RAM from 16 MiB up");
    }

    ElfLoaded loaded;
    if (elf64_load((const void *)(uptr)KERNEL_FILE, stage2_kernel_bytes, alloc_fixed, 0, &loaded) != 0) {
        blog("tweakboot: elf: ");
        blog(loaded.error ? loaded.error : "load failed");
        blog("\n");
        halt();
    }
    blog("tweakboot: kernel entry ");
    hex64(loaded.entry);
    blog(" phys ");
    hex64(loaded.phys_lo);
    blog("-");
    hex64(loaded.phys_hi);
    blog("\n");

    BootPt pt;
    tweak_memset(&pt, 0, sizeof(pt));
    pt.pml4 = pt_new(&pt);
    for (u64 phys = 0; phys < TWEAK_IDENT_LIMIT; phys += (2ull << 20)) {
        map2m(&pt, phys, phys, 2ull);
    }
    for (u32 i = 0; i < loaded.segment_count; i++) {
        const LoadedSegment *seg = &loaded.segments[i];
        u64 flags = (seg->flags & TWEAK_PF_W) ? 2ull : 0ull;
        u64 bytes = (seg->memsz + 0xFFF) & ~0xFFFull;
        for (u64 off = 0; off < bytes; off += 0x1000) {
            map4k(&pt, seg->vaddr + off, seg->paddr + off, flags);
        }
    }

    FbInfo fb = read_fb();
    if (fb.base) {
        blog("tweakboot: framebuffer ");
        hex64(fb.base);
        blog("\n");
    } else {
        blog("tweakboot: no framebuffer\n");
    }

    u64 hpages = (sizeof(TweakHandoff) + 4095) / 4096;
    TweakHandoff *h = alloc_pages(hpages);
    h->magic = TWEAK_HANDOFF_MAGIC;
    h->version = TWEAK_HANDOFF_VERSION;
    h->pml4_phys = (u64)(uptr)pt.pml4;
    h->kernel_entry = loaded.entry;
    h->kernel_phys_lo = loaded.phys_lo;
    h->kernel_phys_hi = loaded.phys_hi;
    h->hhdm_base = TWEAK_HHDM_BASE;
    h->rsdp_phys = find_rsdp();
    h->firmware_revision = 0;
    tweak_memcpy(h->firmware_vendor, "PC BIOS", 8);
    h->fb = fb;
    h->segment_count = loaded.segment_count;
    for (u32 i = 0; i < loaded.segment_count; i++) {
        h->segments[i] = loaded.segments[i];
    }
    h->mem_count = g_mem_count;
    for (u32 i = 0; i < g_mem_count; i++) {
        h->mem[i] = g_mem[i];
    }
    if (add_reserve(h, loaded.phys_lo, loaded.phys_hi - loaded.phys_lo, TWEAK_RESERVE_KERNEL) != 0 ||
        add_reserve(h, BUMP_BASE, ((g_bump - BUMP_BASE) + 4095) & ~4095ull, TWEAK_RESERVE_HANDOFF) != 0 ||
        (fb.base && add_reserve(h, fb.base, fb.size ? fb.size : 4096, TWEAK_RESERVE_FRAMEBUFFER) != 0)) {
        fail("reserve");
    }
    /* Everything allocated after the reserve above would be unreserved. */
    blog("tweakboot: jump\n");
    __asm__ volatile("cli; mov %0, %%cr3" ::"r"(h->pml4_phys) : "memory");
    void (*entry)(TweakHandoff *) = (void (*)(TweakHandoff *))h->kernel_entry;
    entry(h);
    fail("kernel returned");
}

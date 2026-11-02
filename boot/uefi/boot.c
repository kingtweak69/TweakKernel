#include "efi.h"

#include "tweak/bootinfo.h"
#include "tweak/elf.h"
#include "tweak/layout.h"
#include "tweak/string.h"
#include "tweak/uefi_mem.h"
#include "tweak/version.h"

static EFI_SYSTEM_TABLE *g_st;
static EFI_HANDLE g_image;
static EFI_BOOT_SERVICES *g_bs;

static void outb(UINT16 port, UINT8 value) {
    __asm__ volatile("outb %0, %1" ::"a"(value), "Nd"(port));
}

static UINT8 inb(UINT16 port) {
    UINT8 value;
    __asm__ volatile("inb %1, %0" : "=a"(value) : "Nd"(port));
    return value;
}

/* A laptop usually has no COM1. A missing port reads 0xFF, but a chipset
 * UART that is present and switched off can report "never ready" forever,
 * so the port is used only when its scratch register answers. */
static int g_serial;

static void serial_init(void) {
    outb(0x3F8 + 7, 0x5A);
    if (inb(0x3F8 + 7) != 0x5A || inb(0x3F8 + 5) == 0xFF) {
        g_serial = 0;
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

static void serial_putc(char c) {
    if (!g_serial) {
        return;
    }
    UINT32 i = 0;
    while (i < 100000 && (inb(0x3F8 + 5) & 0x20) == 0) {
        i++;
    }
    if (i == 100000) {
        g_serial = 0; /* never became ready: stop waiting on it */
        return;
    }
    outb(0x3F8, (UINT8)c);
}

static void serial_write(const char *s) {
    while (*s) {
        if (*s == '\n') {
            serial_putc('\r');
        }
        serial_putc(*s++);
    }
}

static int g_serial_only;

static void con_write(const char *s) {
    if (g_serial_only || g_st == 0 || g_st->ConOut == 0 || g_st->ConOut->OutputString == 0) {
        return;
    }
    CHAR16 buf[160];
    UINTN n = 0;
    while (*s && n + 2 < 160) {
        if (*s == '\n') {
            buf[n++] = u'\r';
        }
        buf[n++] = (CHAR16)(UINT8)*s++;
    }
    buf[n] = 0;
    g_st->ConOut->OutputString(g_st->ConOut, buf);
}

static void blog(const char *s) {
    serial_write(s);
    con_write(s);
}

static void halt(void) {
    for (;;) {
        __asm__ volatile("hlt");
    }
}

static void fail(const char *msg) {
    blog("tweakboot: FAIL ");
    blog(msg);
    blog("\n");
    halt();
}

static void hex64(UINT64 value) {
    static const char digits[] = "0123456789abcdef";
    char out[19];
    out[0] = '0';
    out[1] = 'x';
    for (int i = 0; i < 16; i++) {
        out[2 + i] = digits[(value >> (60 - 4 * i)) & 0xF];
    }
    out[18] = 0;
    blog(out);
}

/* Progress squares for machines with no serial port: one color per boot
 * step, left to right across the middle of the screen. Shares its layout
 * with kernel/core/earlymark.c (steps 1-2 here, 3-5 in the kernel). */
static void mark(const FbInfo *fb, UINT32 step) {
    static const UINT32 rgb[] = {0xFF0000, 0xFF8000};
    if (!fb->base || fb->format > TWEAK_FB_BGR || step < 1 || step > 2) {
        return;
    }
    UINT32 c = rgb[step - 1];
    if (fb->format == TWEAK_FB_RGB) {
        c = ((c & 0xFF) << 16) | (c & 0xFF00) | ((c >> 16) & 0xFF);
    }
    volatile UINT32 *px = (volatile UINT32 *)(UINTN)fb->base;
    UINT32 x0 = 24 + (step - 1) * 120, y0 = fb->height / 2;
    for (UINT32 y = y0; y < y0 + 96 && y < fb->height; y++) {
        for (UINT32 x = x0; x < x0 + 96 && x < fb->width; x++) {
            px[(UINT64)y * fb->pixels_per_scanline + x] = c;
        }
    }
}

/* Prints n bytes at a physical address (identity-mapped by the firmware). */
static void hexbytes(const char *label, UINT64 phys, UINT32 n) {
    static const char digits[] = "0123456789abcdef";
    const volatile UINT8 *p = (const volatile UINT8 *)(UINTN)phys;
    char out[3 * 16 + 1];
    if (n > 16) {
        n = 16;
    }
    for (UINT32 i = 0; i < n; i++) {
        out[3 * i] = ' ';
        out[3 * i + 1] = digits[p[i] >> 4];
        out[3 * i + 2] = digits[p[i] & 0xF];
    }
    out[3 * n] = 0;
    blog(label);
    blog(out);
    blog("\n");
}

static void *alloc_pages(UINTN pages, UINT32 type) {
    /* Below 4 GiB: the page tables, handoff and memory map must sit inside
     * the identity map the kernel starts on. AllocateAnyPages may return
     * memory above 4 GiB on real machines (QEMU's firmware never does). */
    EFI_PHYSICAL_ADDRESS addr = TWEAK_IDENT_LIMIT - 1;
    EFI_STATUS st = g_bs->AllocatePages(AllocateMaxAddress, type, pages, &addr);
    if (EFI_ERROR(st) || addr == 0) {
        return 0;
    }
    tweak_memset((void *)(UINTN)addr, 0, pages * 4096);
    return (void *)(UINTN)addr;
}

static int alloc_fixed(UINT64 phys, UINT64 bytes, void *ctx) {
    (void)ctx;
    UINTN pages = (bytes + 4095) / 4096;
    EFI_PHYSICAL_ADDRESS addr = phys;
    EFI_STATUS st = g_bs->AllocatePages(AllocateAddress, EfiLoaderData, pages, &addr);
    return EFI_ERROR(st) ? -1 : 0;
}

static const EFI_GUID g_loaded_guid = {0x5B1B31A1, 0x9562, 0x11d2, {0x8E, 0x3F, 0x00, 0xA0, 0xC9, 0x69, 0x72, 0x3B}};
static const EFI_GUID g_sfsp_guid = {0x964E5B22, 0x6459, 0x11d2, {0x8E, 0x39, 0x00, 0xA0, 0xC9, 0x69, 0x72, 0x3B}};
static const EFI_GUID g_gop_guid = {0x9042A9DE, 0x23DC, 0x4A38, {0x96, 0xFB, 0x7A, 0xDE, 0xD0, 0x80, 0x51, 0x6A}};
static const EFI_GUID g_acpi20_guid = {0x8868E871, 0xE4F1, 0x11D3, {0xBC, 0x22, 0x00, 0x80, 0xC7, 0x3C, 0x88, 0x81}};

/* The loader's own file path (MEDIA_FILEPATH device-path nodes) with the
 * file name replaced by KERNEL.ELF. Returns 0 when there is no usable path. */
static int kernel_beside_loader(void *device_path, CHAR16 *out, UINTN cap) {
    const UINT8 *node = (const UINT8 *)device_path;
    UINTN n = 0;
    if (node == 0) return 0;
    for (int guard = 0; guard < 64; guard++) {
        const UINT8 type = node[0], sub = node[1];
        const UINTN len = (UINTN)node[2] | ((UINTN)node[3] << 8);
        if (type == 0x7F || len < 4) break;
        if (type == 4 && sub == 4) {           /* MEDIA_FILEPATH_DP */
            const CHAR16 *text = (const CHAR16 *)(node + 4);
            UINTN chars = (len - 4) / 2;
            /* GRUB splits the path into nodes ("\EFI\X", "Y.EFI") with the
             * separator between them implied: put it back. */
            if (n > 0 && out[n - 1] != u'\\' && chars > 0 && text[0] != u'\\' && text[0] != u'/') {
                if (n + 1 >= cap) return 0;
                out[n++] = u'\\';
            }
            for (UINTN i = 0; i < chars && text[i] != 0; i++) {
                if (n + 1 >= cap) return 0;
                /* GRUB's chainloader passes "/EFI/X/Y.EFI": accept '/' too. */
                const CHAR16 c = text[i] == u'/' ? u'\\' : text[i];
                if (n > 0 && out[n - 1] == u'\\' && c == u'\\') continue;
                out[n++] = c;
            }
        }
        node += len;
    }
    UINTN slash = n;
    while (slash > 0 && out[slash - 1] != u'\\') slash--;
    if (slash == 0) return 0;
    static const CHAR16 name[] = u"KERNEL.ELF";
    UINTN k = 0;
    for (; name[k] != 0; k++) {
        if (slash + k + 1 >= cap) return 0;
        out[slash + k] = name[k];
    }
    out[slash + k] = 0;
    return 1;
}

/* "kernel=PATH" from the load options GRUB's chainloader passes (UTF-16,
 * arguments after the image name, '/' or '\\' separators). */
static int kernel_from_options(const void *options, UINT32 size, CHAR16 *out, UINTN cap) {
    static const CHAR16 key[] = u"kernel=";
    const UINTN keylen = sizeof key / sizeof key[0] - 1;
    const CHAR16 *text = (const CHAR16 *)options;
    const UINTN chars = options ? size / 2 : 0;
    for (UINTN i = 0; i + keylen <= chars; i++) {
        if (i > 0 && text[i - 1] != u' ') continue;
        UINTN k = 0;
        while (k < keylen && text[i + k] == key[k]) k++;
        if (k != keylen) continue;
        UINTN n = 0;
        for (UINTN j = i + keylen; j < chars && text[j] != 0 && text[j] != u' '; j++) {
            if (n + 1 >= cap) return 0;
            out[n++] = text[j] == u'/' ? u'\\' : text[j];
        }
        out[n] = 0;
        return n > 0;
    }
    return 0;
}

static void blog_path(const CHAR16 *path) {
    char narrow[260];
    UINTN i = 0;
    for (; i + 1 < sizeof narrow && path[i] != 0; i++) {
        narrow[i] = path[i] < 128 ? (char)path[i] : '?';
    }
    narrow[i] = 0;
    blog(narrow);
}

/* The loaded image's device path, node by node, for when the kernel beside
 * the loader cannot be found: "tweakboot: image path 01/04 04/04:\\EFI\\X". */
static void blog_file_path(const void *device_path) {
    static const char digits[] = "0123456789abcdef";
    const UINT8 *node = (const UINT8 *)device_path;
    blog("tweakboot: image path");
    for (int guard = 0; node != 0 && guard < 16; guard++) {
        const UINTN len = (UINTN)node[2] | ((UINTN)node[3] << 8);
        if (node[0] == 0x7F || len < 4) break;
        char tag[7] = {' ', digits[node[0] >> 4], digits[node[0] & 0xF], '/',
                       digits[node[1] >> 4], digits[node[1] & 0xF], 0};
        blog(tag);
        if (node[0] == 4 && node[1] == 4) {
            CHAR16 text[128];
            UINTN n = 0;
            const CHAR16 *src = (const CHAR16 *)(node + 4);
            for (; n + 1 < 128 && n < (len - 4) / 2 && src[n] != 0; n++) text[n] = src[n];
            text[n] = 0;
            blog(":");
            blog_path(text);
        }
        node += len;
    }
    blog(node == 0 ? " (none)\n" : "\n");
}

static void *read_kernel(UINTN *size_out) {
    EFI_LOADED_IMAGE_PROTOCOL *loaded = 0;
    EFI_STATUS st = g_bs->HandleProtocol(g_image, (EFI_GUID *)&g_loaded_guid, (void **)&loaded);
    if (EFI_ERROR(st) || loaded == 0 || loaded->DeviceHandle == 0) {
        fail("loaded-image protocol");
    }
    EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *fs = 0;
    st = g_bs->HandleProtocol(loaded->DeviceHandle, (EFI_GUID *)&g_sfsp_guid, (void **)&fs);
    if (EFI_ERROR(st) || fs == 0) {
        fail("simple file system");
    }
    EFI_FILE_PROTOCOL *root = 0;
    st = fs->OpenVolume(fs, &root);
    if (EFI_ERROR(st) || root == 0) {
        fail("open volume");
    }
    /* Which KERNEL.ELF: the path GRUB passes as "kernel=..." (the installer
     * writes one into every entry), else the one next to this loader (so
     * several TweakKernel builds can sit in different EFI directories), else
     * the classic \\EFI\\TWEAK path. */
    EFI_FILE_PROTOCOL *file = 0;
    CHAR16 path[260];
    const char *source = 0;
    st = 1;
    if (kernel_from_options(loaded->LoadOptions, loaded->LoadOptionsSize, path, 260)) {
        source = "(from the boot entry)";
        st = root->Open(root, &file, path, EFI_FILE_MODE_READ, 0);
        if (EFI_ERROR(st) || file == 0) {
            blog("tweakboot: kernel ");
            blog_path(path);
            blog(" from the boot entry cannot be opened\n");
            fail("open KERNEL.ELF");
        }
    }
    if (source == 0 && kernel_beside_loader(loaded->FilePath, path, 260)) {
        st = root->Open(root, &file, path, EFI_FILE_MODE_READ, 0);
        source = !EFI_ERROR(st) && file != 0 ? "(beside the loader)" : 0;
    }
    if (source == 0) {
        static const CHAR16 classic[] = u"\\EFI\\TWEAK\\KERNEL.ELF";
        for (UINTN i = 0; i < sizeof classic / sizeof classic[0]; i++) {
            path[i] = classic[i];
        }
        file = 0;
        st = root->Open(root, &file, path, EFI_FILE_MODE_READ, 0);
        source = "(none beside the loader)";
        blog_file_path(loaded->FilePath);
    }
    blog("tweakboot: kernel ");
    blog_path(path);
    blog(" ");
    blog(source);
    blog("\n");
    if (EFI_ERROR(st) || file == 0) {
        fail("open KERNEL.ELF");
    }
    st = file->SetPosition(file, 0xFFFFFFFFFFFFFFFFULL);
    if (EFI_ERROR(st)) {
        fail("seek end");
    }
    UINT64 size = 0;
    st = file->GetPosition(file, &size);
    if (EFI_ERROR(st) || size < 64 || size > (16ULL << 20)) {
        fail("kernel size");
    }
    st = file->SetPosition(file, 0);
    if (EFI_ERROR(st)) {
        fail("seek start");
    }
    UINTN pages = (UINTN)((size + 4095) / 4096);
    void *buf = alloc_pages(pages, EfiLoaderData);
    if (buf == 0) {
        fail("kernel file buffer");
    }
    UINTN got = (UINTN)size;
    st = file->Read(file, &got, buf);
    file->Close(file);
    root->Close(root);
    if (EFI_ERROR(st) || got != size) {
        fail("read kernel");
    }
    *size_out = (UINTN)size;
    return buf;
}

typedef struct {
    UINT64 *pml4;
    UINT64 pages[64];
    UINT32 count;
} BootPt;

static UINT64 *pt_new(BootPt *pt) {
    if (pt->count >= 64) {
        fail("page-table budget");
    }
    void *page = alloc_pages(1, EfiLoaderData);
    if (page == 0) {
        fail("page-table allocate");
    }
    pt->pages[pt->count++] = (UINT64)(UINTN)page;
    return page;
}

static UINT64 *pt_next(BootPt *pt, UINT64 *entry) {
    if ((*entry & 1ULL) == 0) {
        UINT64 *child = pt_new(pt);
        *entry = (UINT64)(UINTN)child | 3ULL;
    } else if (*entry & (1ULL << 7)) {
        fail("refusing to split a huge page");
    }
    return (UINT64 *)(UINTN)(*entry & ~0xFFFULL);
}

static void map4k(BootPt *pt, UINT64 virt, UINT64 phys, UINT64 flags) {
    UINT64 *pdpt = pt_next(pt, &pt->pml4[(virt >> 39) & 0x1FF]);
    UINT64 *pd = pt_next(pt, &pdpt[(virt >> 30) & 0x1FF]);
    UINT64 *table = pt_next(pt, &pd[(virt >> 21) & 0x1FF]);
    table[(virt >> 12) & 0x1FF] = (phys & ~0xFFFULL) | flags | 1ULL;
}

static void map2m(BootPt *pt, UINT64 virt, UINT64 phys, UINT64 flags) {
    UINT64 *pdpt = pt_next(pt, &pt->pml4[(virt >> 39) & 0x1FF]);
    UINT64 *pd = pt_next(pt, &pdpt[(virt >> 30) & 0x1FF]);
    pd[(virt >> 21) & 0x1FF] = (phys & ~((1ULL << 21) - 1)) | flags | 1ULL | (1ULL << 7);
}

/* Software walk of the loader-built tables (all below 4 GiB, so readable
 * through the identity map). Returns the physical address, or ~0 when not
 * present; *bad is set when a level is user-accessible or no-execute. */
static UINT64 pt_walk(UINT64 pml4, UINT64 virt, int *bad) {
    const UINT64 *t = (const UINT64 *)(UINTN)pml4;
    static const int shift[] = {39, 30, 21, 12};
    *bad = 0;
    for (int lvl = 0; lvl < 4; lvl++) {
        UINT64 e = t[(virt >> shift[lvl]) & 0x1FF];
        if (!(e & 1)) {
            return ~0ULL;
        }
        if ((e & 4) || (e >> 63)) {
            *bad = 1;
        }
        UINT64 next = e & 0x000FFFFFFFFFF000ULL;
        if (lvl > 0 && lvl < 3 && (e & 0x80)) { /* 1 GiB or 2 MiB page */
            UINT64 size = 1ULL << shift[lvl];
            return (next & ~(size - 1)) | (virt & (size - 1));
        }
        if (lvl == 3) {
            return next | (virt & 0xFFF);
        }
        t = (const UINT64 *)(UINTN)next;
    }
    return ~0ULL;
}


static void map_identity_4g(BootPt *pt) {
    for (UINT64 phys = 0; phys < TWEAK_IDENT_LIMIT; phys += (2ULL << 20)) {
        map2m(pt, phys, phys, 2ULL);
    }
}

/* Second row of squares under the progress row: pass/fail checks before
 * the jump (green = pass, magenta = fail), one column per check. */
static void check_square(const FbInfo *fb, UINT32 col, int ok) {
    if (!fb->base || fb->format > TWEAK_FB_BGR) {
        return;
    }
    UINT32 c = ok ? 0x00FF00 : 0xFF00FF;
    if (fb->format == TWEAK_FB_RGB) {
        c = ((c & 0xFF) << 16) | (c & 0xFF00) | ((c >> 16) & 0xFF);
    }
    volatile UINT32 *px = (volatile UINT32 *)(UINTN)fb->base;
    UINT32 x0 = 24 + col * 120, y0 = fb->height / 2 + 120;
    for (UINT32 y = y0; y < y0 + 64 && y < fb->height; y++) {
        for (UINT32 x = x0; x < x0 + 64 && x < fb->width; x++) {
            px[(UINT64)y * fb->pixels_per_scanline + x] = c;
        }
    }
}

/* Identity-maps [lo, hi) with 2 MiB pages when it lies above the 4 GiB
 * identity map (the loader image or its stack on some firmware). */
static void map_high_identity(BootPt *pt, UINT64 lo, UINT64 hi) {
    if (hi <= TWEAK_IDENT_LIMIT) {
        return;
    }
    if (lo < TWEAK_IDENT_LIMIT) {
        lo = TWEAK_IDENT_LIMIT;
    }
    for (UINT64 a = lo & ~((2ULL << 20) - 1); a < hi; a += 2ULL << 20) {
        map2m(pt, a, a, 2ULL);
    }
}

static void map_kernel(BootPt *pt, const ElfLoaded *loaded) {
    for (UINT32 i = 0; i < loaded->segment_count; i++) {
        const LoadedSegment *seg = &loaded->segments[i];
        UINT64 flags = (seg->flags & TWEAK_PF_W) ? 2ULL : 0ULL;
        UINT64 bytes = (seg->memsz + 0xFFF) & ~0xFFFULL;
        for (UINT64 off = 0; off < bytes; off += 0x1000) {
            map4k(pt, seg->vaddr + off, seg->paddr + off, flags);
        }
    }
}

static FbInfo read_fb(void) {
    FbInfo fb;
    tweak_memset(&fb, 0, sizeof(fb));
    fb.format = TWEAK_FB_NONE;
    EFI_GRAPHICS_OUTPUT_PROTOCOL *gop = 0;
    EFI_STATUS st = g_bs->LocateProtocol((EFI_GUID *)&g_gop_guid, 0, (void **)&gop);
    if (EFI_ERROR(st) || gop == 0 || gop->Mode == 0 || gop->Mode->Info == 0 || gop->Mode->FrameBufferBase == 0) {
        return fb;
    }
    EFI_GRAPHICS_OUTPUT_PROTOCOL_MODE *mode = gop->Mode;
    fb.base = mode->FrameBufferBase;
    fb.size = mode->FrameBufferSize;
    fb.width = mode->Info->HorizontalResolution;
    fb.height = mode->Info->VerticalResolution;
    fb.pixels_per_scanline = mode->Info->PixelsPerScanLine;
    fb.format = mode->Info->PixelFormat;
    return fb;
}

static UINT64 find_rsdp(void) {
    if (g_st->ConfigurationTable == 0) {
        return 0;
    }
    for (UINTN i = 0; i < g_st->NumberOfTableEntries; i++) {
        EFI_GUID *g = &g_st->ConfigurationTable[i].VendorGuid;
        if (g->Data1 == g_acpi20_guid.Data1 && g->Data2 == g_acpi20_guid.Data2 &&
            g->Data3 == g_acpi20_guid.Data3 && tweak_memcmp(g->Data4, g_acpi20_guid.Data4, 8) == 0) {
            return (UINT64)(UINTN)g_st->ConfigurationTable[i].VendorTable;
        }
    }
    return 0;
}

static void copy_vendor(char *dst, CHAR16 *src) {
    UINTN i = 0;
    if (src == 0) {
        dst[0] = 0;
        return;
    }
    for (; src[i] && i + 1 < 64; i++) {
        CHAR16 c = src[i];
        dst[i] = (c < 128) ? (char)c : '?';
    }
    dst[i] = 0;
}

static int add_reserve(TweakHandoff *h, UINT64 base, UINT64 length, UINT32 tag) {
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

static void exit_boot_services(TweakHandoff *h, void *map, UINTN map_bytes) {
    g_serial_only = 1;
    for (int attempt = 0; attempt < 8; attempt++) {
        UINTN size = map_bytes;
        UINTN key = 0;
        UINTN desc = 0;
        UINT32 ver = 0;
        EFI_STATUS st = g_bs->GetMemoryMap(&size, map, &key, &desc, &ver);
        if (st == EFI_BUFFER_TOO_SMALL) {
            fail("memory map grew past the reserved buffer");
        }
        if (EFI_ERROR(st) || desc < 40) {
            fail("GetMemoryMap");
        }
        UINT64 count = size / desc;
        h->mem_count = tweak_normalize_uefi_map(map, desc, count, h->mem, TWEAK_MAX_MEM_REGIONS);
        st = g_bs->ExitBootServices(g_image, key);
        if (!EFI_ERROR(st)) {
            g_bs = 0;
            return;
        }
    }
    fail("ExitBootServices");
}

static void load_cr3(UINT64 pml4) {
    __asm__ volatile("mov %0, %%cr3" ::"r"(pml4) : "memory");
}

static UINT64 read_cr0(void) { UINT64 v; __asm__ volatile("mov %%cr0, %0" : "=r"(v)); return v; }
static UINT64 read_cr3(void) { UINT64 v; __asm__ volatile("mov %%cr3, %0" : "=r"(v)); return v; }
static UINT64 read_cr4(void) { UINT64 v; __asm__ volatile("mov %%cr4, %0" : "=r"(v)); return v; }
static UINT64 read_msr(UINT32 msr)
{
    UINT32 lo, hi;
    __asm__ volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
    return ((UINT64)hi << 32) | lo;
}

#define CR4_CET (1ULL << 23)
#define CR4_LA57 (1ULL << 12)

EFI_STATUS EFIAPI efi_main(EFI_HANDLE image, EFI_SYSTEM_TABLE *system) {
    g_image = image;
    g_st = system;
    g_bs = system->BootServices;
    serial_init();
    blog("tweakboot: ");
    blog(TWEAK_KERNEL_NAME);
    blog(" UEFI loader ");
    blog(TWEAK_KERNEL_VERSION);
    blog("\n");
    if (g_bs->SetWatchdogTimer) {
        g_bs->SetWatchdogTimer(0, 0, 0, 0);
    }

    UINTN ksize = 0;
    void *kimage = read_kernel(&ksize);
    ElfLoaded loaded;
    if (elf64_load(kimage, ksize, alloc_fixed, 0, &loaded) != 0) {
        blog("tweakboot: elf: ");
        blog(loaded.error ? loaded.error : "load failed");
        blog("\n");
        halt();
    }
    hexbytes("tweakboot: at 0x200000 after copy (expect f3 0f 1e fa):", loaded.phys_lo, 8);
    /* Every kernel this loader goes with starts with endbr64 (boot.S); one
     * that does not is a stale KERNEL.ELF from an older build, which would
     * hang with no squares of its own. Stop here, while the screen still
     * works, instead of jumping into it. */
    {
        static const UINT8 endbr[4] = {0xF3, 0x0F, 0x1E, 0xFA};
        UINT64 ephys = ~0ULL;
        for (UINT32 i = 0; i < loaded.segment_count; i++) {
            const LoadedSegment *sg = &loaded.segments[i];
            if (loaded.entry >= sg->vaddr && loaded.entry < sg->vaddr + sg->memsz) {
                ephys = sg->paddr + (loaded.entry - sg->vaddr);
            }
        }
        const volatile UINT8 *p = (const volatile UINT8 *)(UINTN)ephys;
        int ok = ephys != ~0ULL && ephys < TWEAK_IDENT_LIMIT;
        for (int i = 0; ok && i < 4; i++) {
            ok = p[i] == endbr[i];
        }
        if (!ok) {
            fail("KERNEL.ELF is older than this loader (no endbr64 at its entry); rebuild and reinstall it");
        }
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
    map_identity_4g(&pt);
    map_kernel(&pt, &loaded);
    /* This loader keeps running for a few instructions after the switch to
     * these tables: its code and stack must stay mapped wherever the
     * firmware put them. */
    {
        EFI_LOADED_IMAGE_PROTOCOL *self = 0;
        if (!EFI_ERROR(g_bs->HandleProtocol(g_image, (EFI_GUID *)&g_loaded_guid, (void **)&self)) && self) {
            UINT64 base = (UINT64)(UINTN)self->ImageBase;
            map_high_identity(&pt, base, base + self->ImageSize);
        }
        UINT64 sp;
        __asm__ volatile("movq %%rsp, %0" : "=r"(sp));
        map_high_identity(&pt, sp > (1ULL << 20) ? sp - (1ULL << 20) : 0, sp + (64ULL << 10));
    }

    FbInfo fb = read_fb();
    if (fb.base >= TWEAK_IDENT_LIMIT && fb.size) {
        UINT64 start = fb.base & ~((2ULL << 20) - 1);
        UINT64 end = fb.base + fb.size;
        for (UINT64 phys = start; phys < end; phys += (2ULL << 20)) {
            map2m(&pt, phys, phys, 2ULL);
        }
    }
    if (fb.base) {
        blog("tweakboot: framebuffer ");
        hex64(fb.base);
        blog("\n");
    } else {
        blog("tweakboot: no framebuffer\n");
    }

    TweakHandoff *handoff = alloc_pages((sizeof(TweakHandoff) + 4095) / 4096, EfiLoaderData);
    if (handoff == 0) {
        fail("handoff allocate");
    }
    handoff->magic = TWEAK_HANDOFF_MAGIC;
    handoff->version = TWEAK_HANDOFF_VERSION;
    handoff->pml4_phys = (UINT64)(UINTN)pt.pml4;
    handoff->kernel_entry = loaded.entry;
    handoff->kernel_phys_lo = loaded.phys_lo;
    handoff->kernel_phys_hi = loaded.phys_hi;
    handoff->hhdm_base = TWEAK_HHDM_BASE;
    handoff->rsdp_phys = find_rsdp();
    handoff->firmware_revision = system->FirmwareRevision;
    copy_vendor(handoff->firmware_vendor, system->FirmwareVendor);
    handoff->fb = fb;
    handoff->segment_count = loaded.segment_count;
    for (UINT32 i = 0; i < loaded.segment_count; i++) {
        handoff->segments[i] = loaded.segments[i];
    }
    if (add_reserve(handoff, loaded.phys_lo, loaded.phys_hi - loaded.phys_lo, TWEAK_RESERVE_KERNEL) != 0) {
        fail("reserve kernel");
    }
    for (UINT32 i = 0; i < pt.count; i++) {
        if (add_reserve(handoff, pt.pages[i], 4096, TWEAK_RESERVE_PAGETABLE) != 0) {
            fail("reserve page tables");
        }
    }
    if (add_reserve(handoff, (UINT64)(UINTN)handoff, ((sizeof(TweakHandoff) + 4095) / 4096) * 4096,
                    TWEAK_RESERVE_HANDOFF) != 0) {
        fail("reserve handoff");
    }
    if (fb.base && add_reserve(handoff, fb.base, fb.size ? fb.size : 4096, TWEAK_RESERVE_FRAMEBUFFER) != 0) {
        fail("reserve framebuffer");
    }

    void *map = alloc_pages(16, EfiLoaderData);
    if (map == 0) {
        fail("memory-map buffer");
    }
    if (add_reserve(handoff, (UINT64)(UINTN)map, 16 * 4096, TWEAK_RESERVE_HANDOFF) != 0) {
        fail("reserve memory map");
    }
    /* CPU state the firmware hands over, for machines with no serial port:
     * QEMU's firmware and a laptop's can differ here (CET, LA57, ...). */
    {
        UINT64 sp;
        __asm__ volatile("movq %%rsp, %0" : "=r"(sp));
        blog("tweakboot: cr0 ");
        hex64(read_cr0());
        blog(" cr3 ");
        hex64(read_cr3());
        blog(" cr4 ");
        hex64(read_cr4());
        blog(" efer ");
        hex64(read_msr(0xC0000080u));
        blog("\n");
        blog("tweakboot: stack ");
        hex64(sp);
        blog(" pml4 ");
        hex64(handoff->pml4_phys);
        blog(" handoff ");
        hex64((UINT64)(UINTN)handoff);
        blog("\n");
        if (read_cr4() & CR4_LA57) {
            fail("firmware left 5-level paging on (LA57); TweakKernel uses 4-level tables");
        }
    }
    hexbytes("tweakboot: at 0x200000 before exit:", loaded.phys_lo, 8);
    blog("tweakboot: exiting boot services\n");
    exit_boot_services(handoff, map, 16 * 4096);
    mark(&handoff->fb, 1); /* red: firmware left, still on its page tables */
    blog("tweakboot: jump\n");
    __asm__ volatile("cli" ::: "memory");
    /* Control-flow enforcement left on by the firmware would trap the
     * indirect call into the kernel (and the kernel never set up shadow
     * stacks): turn it off before the jump. */
    if (read_cr4() & CR4_CET) {
        UINT64 cr4 = read_cr4() & ~CR4_CET;
        __asm__ volatile("mov %0, %%cr4" ::"r"(cr4) : "memory");
    }
    load_cr3(handoff->pml4_phys);
    mark(&handoff->fb, 2); /* orange: on TweakKernel's page tables */
    /* Checks before the jump, second row, left to right:
     *   1 the kernel's first instruction (endbr64) is at its physical address
     *   2 the tables map the entry to that address, supervisor and executable
     *   3 reading through the entry's virtual address returns the same bytes
     *     (no square at all: that read faulted) */
    {
        UINT64 ephys = ~0ULL;
        for (UINT32 i = 0; i < handoff->segment_count; i++) {
            const LoadedSegment *sg = &handoff->segments[i];
            if (handoff->kernel_entry >= sg->vaddr && handoff->kernel_entry < sg->vaddr + sg->memsz) {
                ephys = sg->paddr + (handoff->kernel_entry - sg->vaddr);
            }
        }
        static const UINT8 endbr[4] = {0xF3, 0x0F, 0x1E, 0xFA};
        const volatile UINT8 *p = (const volatile UINT8 *)(UINTN)ephys;
        int ok1 = ephys != ~0ULL && ephys < TWEAK_IDENT_LIMIT;
        for (int i = 0; ok1 && i < 4; i++) {
            ok1 = p[i] == endbr[i];
        }
        check_square(&handoff->fb, 0, ok1);
        int bad = 0;
        UINT64 walked = pt_walk(handoff->pml4_phys, handoff->kernel_entry, &bad);
        check_square(&handoff->fb, 1, walked == ephys && !bad);
        const volatile UINT8 *v = (const volatile UINT8 *)(UINTN)handoff->kernel_entry;
        int ok3 = 1;
        for (int i = 0; i < 4; i++) {
            ok3 = ok3 && v[i] == endbr[i];
        }
        check_square(&handoff->fb, 2, ok3);
    }
    void (*entry)(TweakHandoff *) = (void (*)(TweakHandoff *))handoff->kernel_entry;
    entry(handoff);
    fail("kernel returned");
    return 0;
}

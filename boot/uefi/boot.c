#include "efi.h"

#include "tweak/bootinfo.h"
#include "tweak/ventoy.h"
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

/* Most laptops have no COM1. An absent port can read back "never ready",
 * so it is detected once (scratch register) and then left alone. */
static int g_serial;

static void serial_init(void) {
    outb(0x3F8 + 7, 0xA5);
    if (inb(0x3F8 + 7) != 0xA5) {
        return;
    }
    outb(0x3F8 + 7, 0x5A);
    if (inb(0x3F8 + 7) != 0x5A) {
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
    if (g_serial) {
        for (UINT32 i = 0; i < 100000 && (inb(0x3F8 + 5) & 0x20) == 0; i++) {
        }
        outb(0x3F8, (UINT8)c);
    }
    outb(0xE9, (UINT8)c); /* QEMU's debug console; ignored elsewhere */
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

/* Below 4 GiB: the kernel reaches the handoff, the page tables and the
 * memory map through its identity map and HHDM, which cover 4 GiB. Laptop
 * firmware hands out high memory when it is free to. */
static void *alloc_pages(UINTN pages, UINT32 type) {
    EFI_PHYSICAL_ADDRESS addr = 0xFFFFFFFFULL;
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

/* Reads a file from the loader's own volume; 0 when it is missing (or
 * `must` is set and it fails, which stops the boot). */
static void *read_file(CHAR16 *path, UINT64 max, int must, UINTN *size_out);

static void *read_kernel(UINTN *size_out) {
    return read_file(u"\\EFI\\TWEAK\\KERNEL.ELF", 16ULL << 20, 1, size_out);
}

static void *read_file(CHAR16 *path, UINT64 max, int must, UINTN *size_out) {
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
    EFI_FILE_PROTOCOL *file = 0;
    st = root->Open(root, &file, path, EFI_FILE_MODE_READ, 0);
    if (EFI_ERROR(st) || file == 0) {
        if (!must) {
            root->Close(root);
            return 0;
        }
        fail("open \\\\EFI\\\\TWEAK\\\\KERNEL.ELF");
    }
    st = file->SetPosition(file, 0xFFFFFFFFFFFFFFFFULL);
    if (EFI_ERROR(st)) {
        fail("seek end");
    }
    UINT64 size = 0;
    st = file->GetPosition(file, &size);
    if (EFI_ERROR(st) || size < 64 || size > max) {
        if (!must) {
            file->Close(file);
            root->Close(root);
            return 0;
        }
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

static void map_identity_4g(BootPt *pt) {
    for (UINT64 phys = 0; phys < TWEAK_IDENT_LIMIT; phys += (2ULL << 20)) {
        map2m(pt, phys, phys, 2ULL);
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

/* ---- Ventoy: the image file this boot came from (see tweak/ventoy.h) ---- */
static const EFI_GUID g_vtoy_guid = {0x77772020, 0x2e77, 0x6576, {0x6e, 0x74, 0x6f, 0x79, 0x2e, 0x6e, 0x65, 0x74}};

static UINT64 le64(const UINT8 *p) {
    UINT64 v = 0;
    for (int i = 7; i >= 0; i--) {
        v = (v << 8) | p[i];
    }
    return v;
}

/* Reads VentoyOsParam (Ventoy's normal mode). Without it, a test copy may
 * sit next to the kernel: \EFI\TWEAK\VTOYTEST.BIN, the 512-byte block
 * followed by the location data (make qemu uses this; Ventoy never writes
 * that file). */
static void probe_ventoy(TweakHandoff *h) {
    UINT8 param[VTOY_OS_PARAM_SIZE];
    UINTN size = sizeof(param);
    UINT32 attr = 0;
    const UINT8 *loc = 0;
    UINT32 loc_len = 0;
    EFI_RUNTIME_SERVICES *rt = g_st->RuntimeServices;
    EFI_STATUS st = rt && rt->GetVariable ? rt->GetVariable(u"VentoyOsParam", (EFI_GUID *)&g_vtoy_guid, &attr,
                                                             &size, param)
                                          : 1;
    if (EFI_ERROR(st) && rt && rt->GetVariable) {
        /* Memdisk mode: Ventoy copied the whole image into memory. */
        UINT64 ram[2] = {0, 0}; /* PhyAddr, DiskSize */
        UINTN rsize = sizeof(ram);
        UINT8 *test = 0;
        UINTN tsize = 0;
        EFI_STATUS rs = rt->GetVariable(u"VentoyRamDisk", (EFI_GUID *)&g_vtoy_guid, &attr, &rsize, ram);
        if (EFI_ERROR(rs) || rsize < sizeof(ram)) {
            test = read_file(u"\\EFI\\TWEAK\\VTOYRAM.IMG", 512u << 20, 0, &tsize);
            ram[0] = (UINT64)(UINTN)test;
            ram[1] = tsize;
        }
        if (ram[0] && ram[1] >= (1u << 20) && (ram[0] & 4095) == 0) {
            if (add_reserve(h, ram[0], (ram[1] + 4095) & ~4095ULL, TWEAK_RESERVE_HANDOFF) == 0) {
                h->vtoy.present = VTOY_MODE_RAM;
                h->vtoy.ram_phys = ram[0];
                h->vtoy.ram_size = ram[1];
                h->vtoy.image_size = ram[1];
                blog(test ? "tweakboot: Ventoy memdisk test image (VTOYRAM.IMG)\n"
                          : "tweakboot: booted by Ventoy in memdisk mode\n");
                return;
            }
        }
    }
    if (!EFI_ERROR(st) && size >= VTOY_OS_PARAM_SIZE) {
        UINT64 addr = le64(param + 437);
        UINT32 len = (UINT32)le64(param + 445);
        if (addr && addr < (1ULL << 46) && len <= (1u << 20)) {
            loc = (const UINT8 *)(UINTN)addr;
            loc_len = len;
        }
        blog("tweakboot: booted by Ventoy\n");
    } else {
        UINTN tsize = 0;
        UINT8 *test = read_file(u"\\EFI\\TWEAK\\VTOYTEST.BIN", 1u << 20, 0, &tsize);
        if (!test || tsize < VTOY_OS_PARAM_SIZE) {
            return;
        }
        tweak_memcpy(param, test, VTOY_OS_PARAM_SIZE);
        loc = test + VTOY_OS_PARAM_SIZE;
        loc_len = (UINT32)(tsize - VTOY_OS_PARAM_SIZE);
        blog("tweakboot: Ventoy test parameters (VTOYTEST.BIN)\n");
    }
    TweakVentoy v;
    const VtoyRegion *regions = 0;
    int rc = vtoy_parse(param, VTOY_OS_PARAM_SIZE, loc, loc_len, &v, &regions);
    if (rc != 0) {
        blog("tweakboot: Ventoy parameters not usable (memdisk mode?)\n");
        return;
    }
    UINTN bytes = v.region_count * sizeof(VtoyRegion);
    UINTN pages = (bytes + 4095) / 4096;
    void *copy = alloc_pages(pages, EfiLoaderData);
    if (!copy || add_reserve(h, (UINT64)(UINTN)copy, pages * 4096, TWEAK_RESERVE_HANDOFF) != 0) {
        blog("tweakboot: Ventoy region list: no memory\n");
        return;
    }
    tweak_memcpy(copy, regions, bytes);
    v.regions_phys = (UINT64)(UINTN)copy;
    h->vtoy = v;
    blog("tweakboot: Ventoy image ");
    blog(v.image_path);
    blog("\n");
}

static void load_cr3(UINT64 pml4) {
    __asm__ volatile("mov %0, %%cr3" ::"r"(pml4) : "memory");
}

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
    probe_ventoy(handoff);
    blog("tweakboot: exiting boot services\n");
    exit_boot_services(handoff, map, 16 * 4096);
    blog("tweakboot: jump\n");
    __asm__ volatile("cli" ::: "memory");
    load_cr3(handoff->pml4_phys);
    void (*entry)(TweakHandoff *) = (void (*)(TweakHandoff *))handoff->kernel_entry;
    entry(handoff);
    fail("kernel returned");
    return 0;
}

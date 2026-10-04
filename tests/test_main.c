#include "tweak/bootinfo.h"
#include "tweak/elf.h"
#include "tweak/heap.h"
#include "tweak/layout.h"
#include "tweak/pmm.h"
#include "tweak/string.h"
#include "tweak/uefi_mem.h"
#include "tweak/arch.h"

#include <stdio.h>
#include <stdlib.h>

static int g_failed;
static int g_passed;

static void expect(int cond, const char *name) {
    if (cond) {
        printf("ok %s\n", name);
        g_passed++;
    } else {
        printf("not ok %s\n", name);
        g_failed++;
    }
}

static void test_va(void) {
    X86VaParts p;
    x86_va_split(TWEAK_KERNEL_VMA, &p);
    expect(p.pml4 == 511 && p.pdpt == 510 && p.pd == 0 && p.pt == 0 && p.offset == 0, "va kernel image");
    x86_va_split(TWEAK_HHDM_BASE, &p);
    expect(p.pml4 == 256 && p.pdpt == 0 && p.pd == 0 && p.pt == 0, "va hhdm");
    x86_va_split(TWEAK_HEAP_BASE, &p);
    expect(p.pml4 == 257 && p.pdpt == 0 && p.pd == 0 && p.pt == 0, "va heap");
    expect(TWEAK_KERNEL_VMA != TWEAK_HHDM_BASE && TWEAK_HEAP_BASE != TWEAK_HHDM_BASE, "va distinct slots");
}

static void test_memmap(void) {
    /* Stride is 48, larger than the 40-byte base descriptor, to prove padding is honored. */
    u8 raw[48 * 4];
    tweak_memset(raw, 0xAB, sizeof(raw));
    u32 types[] = {7, 2, 11, 9};
    u64 phys[] = {0x100000, 0x200000, 0xF0000000ULL, 0x3F000000};
    u64 pages[] = {16, 8, 32, 4};
    for (int i = 0; i < 4; i++) {
        u8 *p = raw + (u64)i * 48;
        tweak_memcpy(p + 0, &types[i], 4);
        tweak_memcpy(p + 8, &phys[i], 8);
        tweak_memcpy(p + 24, &pages[i], 8);
    }
    PhysRegion out[8];
    u32 n = tweak_normalize_uefi_map(raw, 48, 4, out, 8);
    expect(n == 4, "memmap count");
    expect(out[0].kind == TWEAK_MEM_USABLE && out[0].length == 16 * 4096ULL, "memmap conventional");
    expect(out[1].kind == TWEAK_MEM_RESERVED && out[1].efi_type == 2, "memmap loader data");
    expect(out[2].kind == TWEAK_MEM_MMIO && out[2].base == 0xF0000000ULL, "memmap mmio stride");
    expect(out[3].kind == TWEAK_MEM_ACPI_RECLAIM, "memmap acpi");
    expect(tweak_uefi_kind(5) == TWEAK_MEM_FIRMWARE, "memmap runtime");
    expect(tweak_normalize_uefi_map(raw, 48, 4, out, 2) == 2, "memmap cap");
}

static void test_pmm(void) {
    PhysRegion regs[2];
    regs[0].base = 0x0;
    regs[0].length = 0x100000;
    regs[0].kind = TWEAK_MEM_USABLE;
    regs[0].efi_type = 7;
    regs[1].base = 0x200000;
    regs[1].length = 0x400000;
    regs[1].kind = TWEAK_MEM_USABLE;
    regs[1].efi_type = 7;
    pmm_init(regs, 2);
    expect(pmm_usable_pages() > 0, "pmm usable");
    expect(pmm_self_test() == 0, "pmm self-test");
    u64 a = pmm_alloc();
    expect(a >= 0x100000, "pmm skips low 1MiB");
    if (a) {
        pmm_free(a);
    }
}

static void test_heap(void) {
    static u8 arena[1024 * 1024];
    heap_init(arena, sizeof(arena), sizeof(arena), 0);
    expect(heap_self_test() == 0, "heap self-test");
    void *p = kmalloc(128);
    void *q = kmalloc(128);
    expect(p && q && p != q, "heap distinct");
    kfree(p);
    kfree(q);
    kfree(0);
}

static void test_elf(const char *path) {
    FILE *f = fopen(path, "rb");
    expect(f != 0, "elf open");
    if (!f) {
        return;
    }
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        expect(0, "elf size");
        return;
    }
    long sz = ftell(f);
    rewind(f);
    u8 *buf = malloc((size_t)sz);
    expect(buf != 0 && fread(buf, 1, (size_t)sz, f) == (size_t)sz, "elf read");
    fclose(f);
    if (!buf) {
        return;
    }
    ElfLoaded info;
    int rc = elf64_inspect(buf, (u64)sz, &info);
    expect(rc == 0, info.error ? info.error : "elf inspect");
    expect(info.entry >= TWEAK_KERNEL_VMA, "elf higher-half entry");
    expect(info.phys_lo == TWEAK_KERNEL_LMA, "elf physical load address");
    expect(info.segment_count >= 2, "elf split segments");
    int saw_write = 0;
    int saw_exec = 0;
    for (u32 i = 0; i < info.segment_count; i++) {
        if (info.segments[i].flags & TWEAK_PF_W) {
            saw_write = 1;
        }
        if ((info.segments[i].flags & TWEAK_PF_X) && (info.segments[i].flags & TWEAK_PF_W) == 0) {
            saw_exec = 1;
        }
    }
    expect(saw_write && saw_exec, "elf text is not writable data");
    free(buf);
}

static void test_handoff_magic(void) {
    u8 bytes[8];
    u64 magic = TWEAK_HANDOFF_MAGIC;
    tweak_memcpy(bytes, &magic, 8);
    expect(bytes[0] == 'T' && bytes[1] == 'W' && bytes[2] == 'K' && bytes[3] == 'B' && bytes[4] == 'O' &&
               bytes[5] == 'O' && bytes[6] == 'T' && bytes[7] == '1',
           "handoff magic ascii");
}

int main(int argc, char **argv) {
    const char *elf = argc > 1 ? argv[1] : "build/kernel.elf";
    test_handoff_magic();
    test_va();
    test_memmap();
    test_pmm();
    test_heap();
    test_elf(elf);
    printf("%d passed, %d failed\n", g_passed, g_failed);
    return g_failed ? 1 : 0;
}

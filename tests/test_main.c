#include "tweak/bootinfo.h"
#include "tweak/elf.h"
#include "tweak/heap.h"
#include "tweak/layout.h"
#include "tweak/pmm.h"
#include "tweak/string.h"
#include "tweak/uefi_mem.h"
#include "tweak/arch.h"
#include "tweak/handle.h"
#include "tweak/sched.h"
#include "tweak/syscall.h"
#include "tweak/userelf.h"
#include "tweak/userva.h"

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

static void test_m1(void) {
    expect(user_span_ok(0x400000, 16) == 0, "user span image");
    expect(user_span_ok(0xFFFFFFFF80000000ULL, 16) != 0, "user span rejects kernel");
    expect(user_span_ok(0x7FFFFFFFFFFFFFF0ULL, 32) != 0, "user span rejects wrap");
    expect(user_span_ok(0x400000, 0) != 0, "user span rejects empty");

    u64 flags = 0;
    expect(user_pte_flags(TWEAK_PF_R | TWEAK_PF_X, &flags) == 0, "pte exec");
    expect((flags & TWEAK_VMM_USER) && (flags & TWEAK_VMM_NX) == 0 && (flags & TWEAK_VMM_WRITE) == 0,
           "pte exec bits");
    expect(user_pte_flags(TWEAK_PF_R | TWEAK_PF_W, &flags) == 0, "pte write");
    expect((flags & TWEAK_VMM_WRITE) && (flags & TWEAK_VMM_NX) && (flags & TWEAK_VMM_USER), "pte write bits");
    expect(user_pte_flags(0, &flags) != 0, "pte empty rejected");
    expect(!tweak_syscall_supported(99) && tweak_syscall_supported(TWEAK_SYS_EXIT), "syscall numbers");

    HandleTable table;
    handle_init(&table);
    i64 id = handle_open(&table, HANDLE_MAP, 0xA00000, 4096, TWEAK_VMM_WRITE);
    HandleEnt ent;
    expect(id == 1 && handle_lookup(&table, id, &ent) == 0 && ent.base == 0xA00000, "handle open");
    expect(handle_lookup(&table, 0, &ent) != 0 && handle_lookup(&table, 99, &ent) != 0, "handle reject");
    expect(handle_lookup(&table, 2, &ent) != 0, "handle empty slot");

    u8 state[3] = {PROC_RUNNING, PROC_READY, PROC_DEAD};
    expect(sched_pick(state, 3, 0) == 1, "sched next ready");
    state[1] = PROC_FAULT;
    expect(sched_pick(state, 3, 0) == 0, "sched skip fault");
    u8 dead[2] = {PROC_DEAD, PROC_FAULT};
    expect(sched_pick(dead, 2, 0) < 0, "sched none");

    unsigned char good[128];
    tweak_memset(good, 0, sizeof(good));
    good[0] = 0x7F;
    good[1] = 'E';
    good[2] = 'L';
    good[3] = 'F';
    good[4] = 2;
    good[5] = 1;
    good[16] = 2;
    good[18] = 62;
    good[24] = 0x00;
    good[25] = 0x00;
    good[26] = 0x40;
    good[32] = 64;
    good[52] = 64;
    good[54] = 56;
    good[56] = 1;
    good[64] = 1;
    good[68] = TWEAK_PF_R | TWEAK_PF_X;
    good[72] = 64;
    good[80] = 0x00;
    good[81] = 0x00;
    good[82] = 0x40;
    good[96] = 1;
    good[104] = 1;
    UserElf info;
    expect(userelf_validate(good, sizeof(good), &info) == 0 && info.entry == 0x400000 && info.segments == 1,
           "user elf accept");
    good[82] = 0x80;
    good[83] = 0xFF;
    good[84] = 0xFF;
    good[85] = 0xFF;
    expect(userelf_validate(good, sizeof(good), &info) != 0, "user elf rejects kernel va");
    good[0] = 0;
    expect(userelf_validate(good, sizeof(good), &info) != 0, "user elf rejects bad magic");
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
    test_m1();
    printf("%d passed, %d failed\n", g_passed, g_failed);
    return g_failed ? 1 : 0;
}

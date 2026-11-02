#include "tweak/pci.h"
#include "tweak/iommu.h"
#include "tweak/vmm.h"
#include "tweak/acpi.h"
#include "tweak/bootinfo.h"
#include "tweak/elf.h"
#include "tweak/heap.h"
#include "tweak/layout.h"
#include "tweak/pmm.h"
#include "tweak/string.h"
#include "tweak/uefi_mem.h"
#include "tweak/arch.h"
#include "tweak/handle.h"
#include "tweak/port.h"
#include "tweak/sched.h"
#include "tweak/syscall.h"
#include "tweak/userelf.h"
#include "tweak/userva.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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

static void test_pmm_high(void) {
    /* Low: 4 MiB at 2 MiB. High: 2 MiB at 4 GiB (the stub's buffer) with a
     * 1 MiB hole in the middle reserved by the memory map. */
    PhysRegion regs[3];
    regs[0] = (PhysRegion){0x200000, 0x400000, TWEAK_MEM_USABLE, 7};
    regs[1] = (PhysRegion){4ULL << 30, 0x80000, TWEAK_MEM_USABLE, 7};
    regs[2] = (PhysRegion){(4ULL << 30) + 0x100000, 0x100000, TWEAK_MEM_USABLE, 7};
    pmm_init(regs, 3);
    u64 low_free = pmm_free_pages();
    expect(pmm_init_high(regs, 3, 8ULL << 30) == 0, "pmm high init");
    /* 512 KiB + 1 MiB usable, minus one page for the bitmap. */
    expect(pmm_high_usable_pages() == 128 + 256, "pmm high usable");
    expect(pmm_high_free_pages() == 128 + 256 - 1, "pmm high bitmap page reserved");
    expect(pmm_free_pages() == low_free + 383, "pmm free counts both");
    expect(pmm_high_self_test() == 0, "pmm high self-test");
    u64 a = pmm_alloc();
    expect(a >= (4ULL << 30), "pmm prefers high pages");
    expect(a != (4ULL << 30), "pmm never hands out the bitmap page");
    u64 l = pmm_alloc_low();
    expect(l && l < (4ULL << 30), "pmm_alloc_low stays low");
    pmm_free(l);
    pmm_reserve((4ULL << 30) + 0x100000, 0x1000);
    u64 n = 0;
    u64 seen_hole = 0;
    u64 got[400];
    for (;;) {
        u64 p = pmm_alloc();
        if (p < (4ULL << 30)) {
            if (p) {
                pmm_free(p);
            }
            break;
        }
        if (p >= (4ULL << 30) + 0x80000 && p < (4ULL << 30) + 0x100000) {
            seen_hole = 1;
        }
        if (p == (4ULL << 30) + 0x100000) {
            seen_hole = 1;
        }
        got[n++] = p;
    }
    expect(n == 383 - 1 - 1, "pmm high exhausts after every free page (minus a and the reserve)");
    expect(!seen_hole, "pmm high skips the hole and the reserved page");
    expect(pmm_high_free_pages() == 0, "pmm high empty");
    u64 fallback = pmm_alloc();
    expect(fallback && fallback < (4ULL << 30), "pmm falls back to low when high is empty");
    pmm_free(fallback);
    for (u64 i = 0; i < n; i++) {
        pmm_free(got[i]);
    }
    pmm_free(a);
    expect(pmm_high_free_pages() == 383 - 1, "pmm high balanced after frees");
    /* Contiguous: the first 64-aligned free run is 4 GiB + 256 KiB (page 0
     * holds the bitmap, so the run at 4 GiB is broken). */
    u64 c = pmm_alloc_contig(64, 64);
    expect(c == (4ULL << 30) + 0x40000, "pmm contig aligned run in high RAM");
    u64 c2 = pmm_alloc_contig(64, 64);
    expect(c2 && c2 != c && (c2 & (64 * 4096 - 1)) == 0, "pmm contig second run");
    expect(pmm_alloc_contig(300, 1) < (4ULL << 30), "pmm contig too big for high falls back low");
    for (u64 i = 0; i < 64; i++) {
        pmm_free(c + i * 4096);
        pmm_free(c2 + i * 4096);
    }
    expect(pmm_high_free_pages() == 383 - 1, "pmm contig balanced");

    /* M7c: AMD-Vi page tables, built in the simulated high RAM. */
    IoPt pt;
    u64 free0 = pmm_free_pages();
    expect(iopt_init(&pt) == 0 && pt.pages == 1, "iopt init");
    expect(iopt_map(&pt, 0x10000, 0x123000, 1) == 0, "iopt map rw");
    expect(iopt_map(&pt, 0x11000, 0x456000, 0) == 0, "iopt map ro");
    expect(iopt_map(&pt, 0x10000, 0x789000, 1) == -1, "iopt no double map");
    expect(iopt_map(&pt, 0x10001, 0x789000, 1) == -1, "iopt alignment");
    expect(iopt_map(&pt, 1ULL << 48, 0x789000, 1) == -1, "iopt iova limit");
    expect(iopt_map(&pt, 0x7FFFFFFFF000ULL, 0xABC000, 1) == 0, "iopt top of the 48-bit space");
    expect(pt.pages == 1 + 3 + 3, "iopt shares the low walk, builds a second for the top");
    u64 ph = 0;
    int w = 0;
    expect(iopt_lookup(&pt, 0x10010, &ph, &w) == 0 && ph == 0x123010 && w == 1, "iopt lookup rw + offset");
    expect(iopt_lookup(&pt, 0x11000, &ph, &w) == 0 && ph == 0x456000 && w == 0, "iopt lookup ro");
    expect(iopt_lookup(&pt, 0x12000, &ph, &w) != 0, "iopt lookup hole");
    /* Entry encoding: leaf PR|FC|IR|IW, directory NextLevel = child level. */
    u64 *root = (u64 *)(uptr)vmm_hhdm(pt.root);
    expect(((root[0] >> 9) & 7) == 3 && (root[0] & 1) && (root[0] >> 61 & 3) == 3, "iopt pde next level 3, rw");
    expect(iopt_unmap(&pt, 0x10000, &ph) == 0 && ph == 0x123000, "iopt unmap returns phys");
    expect(iopt_unmap(&pt, 0x10000, &ph) != 0, "iopt unmap twice");
    expect(iopt_lookup(&pt, 0x10000, &ph, &w) != 0, "iopt unmapped gone");
    expect(iopt_destroy(&pt) == 7 && pmm_free_pages() == free0, "iopt destroy frees every table");
}

static void test_pci_acpi(void) {
    PciBar b;
    /* 32-bit memory BAR, 16 MiB, prefetchable. */
    expect(pci_bar_decode(0x80000008u, 0, 0xFF000008u, 0, &b) == 1 && b.kind == PCI_BAR_MEM32 &&
               b.base == 0x80000000u && b.size == (16u << 20) && b.prefetch,
           "pci bar mem32 pref");
    /* 64-bit BAR above 4 GiB, 16 KiB. */
    expect(pci_bar_decode(0x00000004u, 0xC0u, 0xFFFFC004u, 0xFFFFFFFFu, &b) == 2 && b.kind == PCI_BAR_MEM64 &&
               b.base == 0xC000000000ULL && b.size == 0x4000 && !b.prefetch,
           "pci bar mem64 high");
    /* 64-bit BAR of 8 GiB (size bits reach the upper half). */
    expect(pci_bar_decode(0x0000000Cu, 0x4u, 0x0000000Cu, 0xFFFFFFFEu, &b) == 2 && b.size == (8ULL << 30),
           "pci bar mem64 8GiB");
    /* I/O BARs, with and without the upper 16 bits reading back. */
    expect(pci_bar_decode(0x6041u, 0, 0xFFFFFFE1u, 0, &b) == 1 && b.kind == PCI_BAR_IO && b.base == 0x6040 &&
               b.size == 0x20,
           "pci bar io");
    expect(pci_bar_decode(0x6001u, 0, 0x0000FFC1u, 0, &b) == 1 && b.size == 0x40, "pci bar io 16-bit readback");
    expect(pci_bar_decode(0, 0, 0, 0, &b) == 0, "pci bar unimplemented");
    u8 t[36] = {'A', 'P', 'I', 'C', 36};
    u8 sum = 0;
    for (int i = 0; i < 35; i++) sum = (u8)(sum + t[i]);
    t[35] = (u8)(0x100 - sum);
    expect(acpi_checksum_ok(t, 36), "acpi checksum ok");
    t[10] ^= 1;
    expect(!acpi_checksum_ok(t, 36), "acpi checksum bad");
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

static void put_u16(u8 *p, u16 v) {
    p[0] = (u8)v;
    p[1] = (u8)(v >> 8);
}

static void put_u32(u8 *p, u32 v) {
    p[0] = (u8)v;
    p[1] = (u8)(v >> 8);
    p[2] = (u8)(v >> 16);
    p[3] = (u8)(v >> 24);
}

static void put_u64(u8 *p, u64 v) {
    for (int i = 0; i < 8; i++) {
        p[i] = (u8)(v >> (8 * i));
    }
}

static void elf_hdr(u8 *b, u16 type, u64 entry, u16 phnum) {
    tweak_memset(b, 0, 256);
    b[0] = 0x7F;
    b[1] = 'E';
    b[2] = 'L';
    b[3] = 'F';
    b[4] = 2;
    b[5] = 1;
    put_u16(b + 16, type);
    put_u16(b + 18, TWEAK_EM_X86_64);
    put_u64(b + 24, entry);
    put_u64(b + 32, 64);
    put_u16(b + 52, 64);
    put_u16(b + 54, 56);
    put_u16(b + 56, phnum);
}

static void elf_phdr(u8 *b, int index, u32 type, u32 flags, u64 vaddr, u64 memsz) {
    u8 *p = b + 64 + index * 56;
    put_u32(p + 0, type);
    put_u32(p + 4, flags);
    put_u64(p + 8, 0);
    put_u64(p + 16, vaddr);
    put_u64(p + 32, 1);
    put_u64(p + 40, memsz);
    put_u64(p + 48, 0x1000);
}

static void test_m1(const char *kernel_elf) {
    expect(user_canonical(0x400000) && !user_canonical(0x0000800000000000ULL), "user canonical");
    expect(user_span_ok(0x400000, 16) == 0, "user span image");
    expect(user_span_ok(0xFFFFFFFF80000000ULL, 16) != 0, "user span rejects kernel");
    expect(user_span_ok(0x0000800000000000ULL, 16) != 0, "user span rejects noncanonical");
    expect(user_span_ok(0x7FFFFFFFFFFFFFF0ULL, 32) != 0, "user span rejects wrap");
    expect(user_span_ok(0x00007FFFFFFFFFFFULL, 2) != 0, "user span rejects past canonical");
    expect(user_span_ok(0x00007FFFFFFFFFFFULL, 1) == 0, "user span last canonical byte");
    expect(user_span_ok(0x400000, 0) != 0, "user span rejects empty");
    u64 pages = 0;
    expect(user_span_pages(0x400FF0, 32, &pages) == 0 && pages == 2, "user span two pages");
    expect(user_span_pages(0xFFFFFFFF80000000ULL, 16, &pages) != 0, "user span pages reject kernel");

    u64 flags = 0;
    expect(user_pte_flags(TWEAK_PF_R | TWEAK_PF_X, &flags) == 0, "pte exec");
    expect((flags & TWEAK_VMM_USER) && (flags & TWEAK_VMM_NX) == 0 && (flags & TWEAK_VMM_WRITE) == 0,
           "pte exec bits");
    expect(user_pte_flags(TWEAK_PF_R | TWEAK_PF_W, &flags) == 0, "pte write");
    expect((flags & TWEAK_VMM_WRITE) && (flags & TWEAK_VMM_NX) && (flags & TWEAK_VMM_USER), "pte write bits");
    expect(user_pte_flags(TWEAK_PF_R | TWEAK_PF_W | TWEAK_PF_X, &flags) != 0, "pte rejects write+exec");
    expect(user_pte_flags(0, &flags) != 0, "pte empty rejected");

    u64 parent = TWEAK_VMM_PRESENT | TWEAK_VMM_USER | TWEAK_VMM_WRITE;
    u64 data = parent | TWEAK_VMM_NX;
    u64 code = TWEAK_VMM_PRESENT | TWEAK_VMM_USER;
    expect(user_pte_chain_ok(parent, parent, parent, data, 1) == 0, "user chain data");
    expect(user_pte_chain_ok(parent, parent, parent, code, 0) == 0, "user chain read code");
    expect(user_pte_chain_ok(parent, parent, parent, code, 1) != 0, "user chain write code");
    expect(user_pte_chain_ok(parent & ~TWEAK_VMM_USER, parent, parent, data, 0) != 0, "user chain parent kernel");
    expect(user_pte_chain_ok(parent, parent, parent | TWEAK_VMM_PS, data, 0) != 0, "user chain huge page");
    expect(user_pte_chain_ok(parent, parent, parent, data | (1ULL << 7), 1) == 0, "user chain PAT leaf (WC)");
    expect(user_pte_chain_ok(parent, parent, parent & ~TWEAK_VMM_WRITE, data, 1) != 0, "user chain parent not writable");

    expect(user_resume_sysret_ok(0x400000, 0x202, TWEAK_USER_CS) == 1, "sysret canonical");
    expect(user_resume_sysret_ok(0x00007FFFFFFFFFFFULL, 0x202, TWEAK_USER_CS) == 1, "sysret last canonical");
    expect(user_resume_sysret_ok(0x0000800000000000ULL, 0x202, TWEAK_USER_CS) == 0, "sysret noncanonical");
    expect(user_resume_sysret_ok(0xFFFFFFFF80000000ULL, 0x202, TWEAK_USER_CS) == 0, "sysret kernel rip");
    expect(user_resume_sysret_ok(0x400000, 0x202, TWEAK_KERNEL_CS) == 0, "sysret kernel cs");
    expect(user_resume_sysret_ok(0x400000, 0x202 | (3ULL << 12), TWEAK_USER_CS) == 0, "sysret iopl");
    expect(user_resume_sysret_ok(0x400000, 0x202 | (1ULL << 17), TWEAK_USER_CS) == 0, "sysret vm");
    expect(user_resume_sysret_ok(0x400000, 0x202 | (1ULL << 14), TWEAK_USER_CS) == 0, "sysret nt");
    expect(user_resume_sysret_ok(0x400000, 0x200, TWEAK_USER_CS) == 0, "sysret reserved flag");

    expect(user_fault_contained(14, TWEAK_USER_CS) == 1, "contain page fault");
    expect(user_fault_contained(13, TWEAK_USER_CS) == 1, "contain general protection");
    expect(user_fault_contained(6, TWEAK_USER_CS) == 1, "contain undefined opcode");
    expect(user_fault_contained(14, TWEAK_KERNEL_CS) == 0, "kernel fault not contained");
    expect(user_fault_contained(8, TWEAK_USER_CS) == 0, "double fault not contained");
    expect(user_fault_contained(2, TWEAK_USER_CS) == 0, "nmi not contained");
    expect(user_fault_contained(18, TWEAK_USER_CS) == 0, "machine check not contained");

    expect(!tweak_syscall_supported(99) && tweak_syscall_supported(TWEAK_SYS_EXIT), "syscall numbers");
    expect(TWEAK_ABI_VERSION == 2, "abi version");
    expect(tweak_syscall_supported(TWEAK_SYS_SLEEP) && tweak_syscall_supported(TWEAK_SYS_SPAWN) &&
               tweak_syscall_supported(TWEAK_SYS_WAIT) && tweak_syscall_supported(TWEAK_SYS_INHERIT),
           "m2 syscall numbers");
    expect(!tweak_syscall_supported(TWEAK_SYS_COUNT), "syscall count is not a call");

    HandleTable table;
    HandleTable other;
    handle_init(&table);
    handle_init(&other);
    i64 id = handle_open(&table, HANDLE_MAP, 0xA00000, 4096, TWEAK_VMM_WRITE);
    HandleEnt ent;
    expect(id == ((1 << HANDLE_GEN_SHIFT) | 1), "handle id encodes generation");
    expect(handle_lookup(&table, id, HANDLE_MAP, &ent) == 0 && ent.base == 0xA00000, "handle open");
    expect(handle_lookup(&table, 0, HANDLE_MAP, &ent) != 0, "handle rejects zero");
    expect(handle_lookup(&table, -1, HANDLE_MAP, &ent) != 0, "handle rejects negative");
    expect(handle_lookup(&table, 1, HANDLE_MAP, &ent) != 0, "handle rejects bare slot");
    expect(handle_lookup(&table, 0x7FFFFFFFFFFFFFFFLL, HANDLE_MAP, &ent) != 0, "handle rejects overflow");
    expect(handle_lookup(&other, id, HANDLE_MAP, &ent) != 0, "handle rejects other table");
    expect(handle_lookup(&table, id, HANDLE_MAP + 1, &ent) != 0, "handle rejects wrong type");
    expect(handle_open(&table, HANDLE_MAP, 0xFFFFFFFF80000000ULL, 4096, 0) < 0, "handle rejects kernel pointer");
    expect(handle_close(&table, id) == 0, "handle close");
    expect(handle_lookup(&table, id, HANDLE_MAP, &ent) != 0, "handle stale after close");
    i64 reopened = handle_open(&table, HANDLE_MAP, 0xA00000, 4096, TWEAK_VMM_WRITE);
    expect(reopened == ((2 << HANDLE_GEN_SHIFT) | 1) && reopened != id, "handle generation bumped");
    expect(handle_lookup(&table, reopened, HANDLE_MAP, &ent) == 0, "handle new generation");
    expect(handle_lookup(&table, id, HANDLE_MAP, &ent) != 0, "handle old generation still dead");
    handle_init(&table);
    for (int i = 0; i < HANDLE_SLOTS; i++) {
        table.ent[i].generation = 0;
    }
    expect(handle_open(&table, HANDLE_MAP, 0xA00000, 4096, 0) < 0, "handle generation exhausted");

    handle_init(&table);
    i64 port_id = handle_open(&table, HANDLE_PORT, 1, 0, HANDLE_RIGHT_SEND);
    expect(port_id > 0, "port handle open");
    expect(handle_lookup_rights(&table, port_id, HANDLE_PORT, HANDLE_RIGHT_SEND, &ent) == 0, "rights allow send");
    expect(handle_lookup_rights(&table, port_id, HANDLE_PORT, HANDLE_RIGHT_RECV, &ent) == -2, "rights deny recv");
    expect(handle_lookup_rights(&table, port_id, HANDLE_MAP, HANDLE_RIGHT_SEND, &ent) == -1, "rights wrong type");
    expect(handle_open(&table, HANDLE_PROC, 3, 9, HANDLE_RIGHT_WAIT) > 0, "proc handle open");

    u8 state[3] = {PROC_RUNNING, PROC_READY, PROC_DEAD};
    expect(sched_check(state, 3) == 0, "sched one running");
    expect(sched_pick(state, 3, 0) == 1, "sched next ready");
    state[1] = PROC_FAULT;
    expect(sched_pick(state, 3, 0) == 0, "sched skip fault");
    u8 dead[3] = {PROC_DEAD, PROC_FAULT, PROC_UNUSED};
    expect(sched_pick(dead, 3, 0) < 0, "sched never picks dead");
    u8 both[2] = {PROC_RUNNING, PROC_RUNNING};
    expect(sched_check(both, 2) != 0 && sched_pick(both, 2, 0) < 0, "sched rejects two running");
    u8 bad[1] = {9};
    expect(sched_check(bad, 1) != 0 && sched_pick(bad, 1, 0) < 0, "sched rejects unknown state");
    u8 blocked[3] = {PROC_RUNNING, PROC_BLOCKED, PROC_READY};
    expect(sched_check(blocked, 3) == 0 && sched_pick(blocked, 3, 0) == 2, "sched skips blocked");
    u8 zombie[2] = {PROC_ZOMBIE, PROC_BLOCKED};
    expect(sched_check(zombie, 2) == 0 && sched_pick(zombie, 2, 0) < 0, "sched skips zombie");

    int port = port_create();
    expect(port >= 0, "port create");
    char ping[4] = {'p', 'i', 'n', 'g'};
    expect(port_send(port, ping, 4) == 0, "port send");
    char got[8];
    u32 n = 0;
    expect(port_recv(port, got, 8, &n) == 0 && n == 4 && got[0] == 'p' && got[3] == 'g', "port recv");
    expect(port_recv(port, got, 8, &n) == -1, "port empty");
    expect(port_send(port, ping, 4) == 0 && port_send(port, ping, 4) == 0 && port_send(port, ping, 4) == 0 &&
               port_send(port, ping, 4) == 0 && port_send(port, ping, 4) == -1,
           "port full");
    port_unref(port);
    expect(port_send(port, ping, 4) == -2, "port closed");
    int again = port_create();
    expect(again == port, "port slot reused");
    port_ref(again);
    port_unref(again);
    expect(port_send(again, ping, 4) == 0, "port ref keeps queue");
    port_unref(again);

    u64 cursor = TWEAK_USER_MAP_BASE;
    UserMapTxn txn;
    expect(user_map_txn_begin(&txn, cursor, TWEAK_USER_MAP_BASE, TWEAK_USER_MAP_LIMIT, 0) != 0, "map rejects empty");
    expect(user_map_txn_begin(&txn, cursor, TWEAK_USER_MAP_BASE, TWEAK_USER_MAP_LIMIT, (1024u * 1024u) + 1) != 0,
           "map rejects huge");
    expect(user_map_txn_begin(&txn, TWEAK_USER_MAP_LIMIT - 4096, TWEAK_USER_MAP_BASE, TWEAK_USER_MAP_LIMIT, 8192) != 0,
           "map rejects window overflow");
    expect(user_map_txn_begin(&txn, cursor, TWEAK_USER_MAP_BASE, TWEAK_USER_MAP_LIMIT, 100) == 0 && txn.bytes == 4096 &&
               txn.need == 1,
           "map rounds up");
    user_map_txn_note(&txn);
    expect(user_map_txn_finish(&txn, &cursor, 0) != 0 && cursor == TWEAK_USER_MAP_BASE, "map no commit without handle");
    expect(user_map_txn_finish(&txn, &cursor, 1) == 0 && cursor == TWEAK_USER_MAP_BASE + 4096, "map commit");
    u64 stuck = TWEAK_USER_MAP_BASE;
    expect(user_map_txn_begin(&txn, stuck, TWEAK_USER_MAP_BASE, TWEAK_USER_MAP_LIMIT, 8192) == 0, "map two pages");
    user_map_txn_note(&txn);
    expect(user_map_txn_finish(&txn, &stuck, 1) != 0 && stuck == TWEAK_USER_MAP_BASE, "map rolls back short span");

    unsigned char good[256];
    elf_hdr(good, TWEAK_ET_EXEC, 0x400000, 1);
    elf_phdr(good, 0, TWEAK_PT_LOAD, TWEAK_PF_R | TWEAK_PF_X, 0x400000, 0x1000);
    UserElf info;
    expect(userelf_validate(good, sizeof(good), &info) == 0 && info.entry == 0x400000 && info.segments == 1,
           "user elf accept");
    elf_hdr(good, 3, 0x400000, 1);
    elf_phdr(good, 0, TWEAK_PT_LOAD, TWEAK_PF_R | TWEAK_PF_X, 0x400000, 0x1000);
    expect(userelf_validate(good, sizeof(good), &info) != 0, "user elf rejects ET_DYN");
    elf_hdr(good, TWEAK_ET_EXEC, 0x400000, 1);
    elf_phdr(good, 0, TWEAK_PT_LOAD, TWEAK_PF_R | TWEAK_PF_W | TWEAK_PF_X, 0x400000, 0x1000);
    expect(userelf_validate(good, sizeof(good), &info) != 0, "user elf rejects write+exec");
    elf_hdr(good, TWEAK_ET_EXEC, 0x400000, 1);
    elf_phdr(good, 0, TWEAK_PT_INTERP, TWEAK_PF_R, 0x400000, 0x1000);
    expect(userelf_validate(good, sizeof(good), &info) != 0, "user elf rejects PT_INTERP");
    elf_hdr(good, TWEAK_ET_EXEC, 0x400000, 2);
    elf_phdr(good, 0, TWEAK_PT_LOAD, TWEAK_PF_R | TWEAK_PF_X, 0x400000, 0x2000);
    elf_phdr(good, 1, TWEAK_PT_LOAD, TWEAK_PF_R, 0x401000, 0x1000);
    expect(userelf_validate(good, sizeof(good), &info) != 0, "user elf rejects overlap");
    elf_hdr(good, TWEAK_ET_EXEC, 0x400000, 1);
    elf_phdr(good, 0, TWEAK_PT_LOAD, TWEAK_PF_R | TWEAK_PF_X, 0xFFFFFFFF80000000ULL, 0x1000);
    expect(userelf_validate(good, sizeof(good), &info) != 0, "user elf rejects kernel va");
    elf_hdr(good, TWEAK_ET_EXEC, 0x400000, 1);
    elf_phdr(good, 0, TWEAK_PT_LOAD, TWEAK_PF_R | TWEAK_PF_W, 0x400000, 0x1000);
    expect(userelf_validate(good, sizeof(good), &info) != 0, "user elf rejects non-exec entry");
    elf_hdr(good, TWEAK_ET_EXEC, 0x401000, 1);
    elf_phdr(good, 0, TWEAK_PT_LOAD, TWEAK_PF_R | TWEAK_PF_X, 0x400000, 0x1000);
    expect(userelf_validate(good, sizeof(good), &info) != 0, "user elf rejects entry outside");
    /* M6: PT_GNU_STACK sizes the stack and moves the image window's floor. */
    elf_hdr(good, TWEAK_ET_EXEC, 0x400000, 1);
    elf_phdr(good, 0, TWEAK_PT_LOAD, TWEAK_PF_R | TWEAK_PF_X, 0x400000, 0x1000);
    expect(userelf_validate(good, sizeof(good), &info) == 0 && info.stack_pages == TWEAK_USER_STACK_PAGES,
           "user elf default stack");
    elf_hdr(good, TWEAK_ET_EXEC, 0x400000, 2);
    elf_phdr(good, 0, TWEAK_PT_LOAD, TWEAK_PF_R | TWEAK_PF_X, 0x400000, 0x1000);
    elf_phdr(good, 1, TWEAK_PT_GNU_STACK, TWEAK_PF_R | TWEAK_PF_W, 0, (1ULL << 20) + 1);
    expect(userelf_validate(good, sizeof(good), &info) == 0 && info.stack_pages == 257, "user elf stack rounds up");
    elf_hdr(good, TWEAK_ET_EXEC, 0x400000, 2);
    elf_phdr(good, 0, TWEAK_PT_GNU_STACK, TWEAK_PF_R | TWEAK_PF_W, 0, 4096);
    elf_phdr(good, 1, TWEAK_PT_LOAD, TWEAK_PF_R | TWEAK_PF_X, 0x400000, 0x1000);
    expect(userelf_validate(good, sizeof(good), &info) == 0 && info.stack_pages == TWEAK_USER_STACK_PAGES,
           "user elf stack has a floor");
    elf_hdr(good, TWEAK_ET_EXEC, 0x400000, 2);
    elf_phdr(good, 0, TWEAK_PT_LOAD, TWEAK_PF_R | TWEAK_PF_X, 0x400000, 0x1000);
    elf_phdr(good, 1, TWEAK_PT_GNU_STACK, TWEAK_PF_R | TWEAK_PF_W, 0,
             (u64)TWEAK_USER_STACK_MAX_PAGES * 4096 + 4096);
    expect(userelf_validate(good, sizeof(good), &info) != 0, "user elf rejects huge stack");
    /* A large image that ends right at its stack's floor fits; one page more
     * collides with the stack. */
    u64 floor8 = TWEAK_USER_STACK_TOP - (8ULL << 20);
    elf_hdr(good, TWEAK_ET_EXEC, 0x400000, 3);
    elf_phdr(good, 0, TWEAK_PT_LOAD, TWEAK_PF_R | TWEAK_PF_X, 0x400000, 0x1000);
    elf_phdr(good, 1, TWEAK_PT_LOAD, TWEAK_PF_R | TWEAK_PF_W, 0x401000, floor8 - 0x401000);
    elf_phdr(good, 2, TWEAK_PT_GNU_STACK, TWEAK_PF_R | TWEAK_PF_W, 0, 8ULL << 20);
    expect(userelf_validate(good, sizeof(good), &info) == 0 && info.stack_pages == 2048,
           "user elf fills the window to its stack");
    elf_phdr(good, 1, TWEAK_PT_LOAD, TWEAK_PF_R | TWEAK_PF_W, 0x401000, floor8 - 0x401000 + 0x1000);
    expect(userelf_validate(good, sizeof(good), &info) != 0, "user elf rejects segment over its stack");
    expect(TWEAK_USER_STACK_TOP <= TWEAK_USER_MAP_BASE && TWEAK_USER_MAP_LIMIT <= 0x10000000ULL,
           "layout: stack, legacy window, then VM territory");
    good[0] = 0;
    expect(userelf_validate(good, sizeof(good), &info) != 0, "user elf rejects bad magic");

    const char *slash = strrchr(kernel_elf, '/');
    if (slash == 0) {
        expect(0, "user elf path");
        return;
    }
    const char *names[] = {"init.elf", "worker.elf", "fault.elf", "ud.elf", "m2parent.elf",
                           "m2child.elf", "m2hold.elf"};
    for (unsigned n = 0; n < 7; n++) {
        char path[512];
        snprintf(path, sizeof(path), "%.*s/user/%s", (int)(slash - kernel_elf), kernel_elf, names[n]);
        FILE *elf = fopen(path, "rb");
        expect(elf != 0, path);
        if (!elf) {
            continue;
        }
        if (fseek(elf, 0, SEEK_END) != 0) {
            fclose(elf);
            expect(0, "user elf size");
            continue;
        }
        long sz = ftell(elf);
        rewind(elf);
        u8 *buf = malloc((size_t)sz);
        int read_ok = buf != 0 && fread(buf, 1, (size_t)sz, elf) == (size_t)sz;
        fclose(elf);
        expect(read_ok, "user elf read");
        if (!read_ok) {
            free(buf);
            continue;
        }
        int rc = userelf_validate(buf, (u64)sz, &info);
        expect(rc == 0 && info.entry == 0x400000, info.error ? info.error : path);
        int wx = 0;
        for (u32 s = 0; s < info.segments; s++) {
            if ((info.flags[s] & TWEAK_PF_W) && (info.flags[s] & TWEAK_PF_X)) {
                wx = 1;
            }
        }
        expect(!wx, "linked user elf is not write+exec");
        free(buf);
    }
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
    test_pmm_high();
    test_pci_acpi();
    test_heap();
    test_elf(elf);
    test_m1(elf);
    printf("%d passed, %d failed\n", g_passed, g_failed);
    return g_failed ? 1 : 0;
}

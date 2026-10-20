/* Production paging.c and usercopy.c, with ONLY hardware/physical-allocation
 * seams replaced here. No test branches exist in the runtime implementation. */
#include "tweak/arch.h"
#include "tweak/layout.h"
#include "tweak/usercopy.h"
#include "tweak/string.h"
#include <stdio.h>
#include <stdlib.h>

#define PAGES 64
static u8 ram[PAGES][4096];
static int used[PAGES], budget = -1, live, passed, failed;
static u64 current;
#define CHECK(c) do { if (c) passed++; else { failed++; printf("FAIL line %d: %s\n", __LINE__, #c); } } while (0)
u64 pmm_alloc(void) {
    if (!budget) return 0;
    for (int i = 1; i < PAGES; i++) if (!used[i]) {
        used[i] = 1; live++;
        if (budget > 0) budget--;
        return (u64)i * 4096;
    }
    return 0;
}
void pmm_free(u64 phys) {
    if (!phys || phys % 4096 || phys / 4096 >= PAGES || !used[phys / 4096]) abort();
    used[phys / 4096] = 0; live--;
}
void *arch_page_pointer(u64 phys, int hhdm) {
    (void)hhdm;
    if (phys / 4096 >= PAGES || !used[phys / 4096]) abort();
    return ram[phys / 4096] + phys % 4096;
}
void arch_invalidate_page(u64 va) { (void)va; }
u64 arch_read_cr3(void) { return current; }
void arch_load_cr3(u64 phys) { current = phys; }
static u64 *leaf(u64 root, u64 va) {
    u64 *p = arch_page_pointer(root, 1);
    p = arch_page_pointer(p[(va >> 39) & 511] & 0x000FFFFFFFFFF000ULL, 1);
    p = arch_page_pointer(p[(va >> 30) & 511] & 0x000FFFFFFFFFF000ULL, 1);
    p = arch_page_pointer(p[(va >> 21) & 511] & 0x000FFFFFFFFFF000ULL, 1);
    return &p[(va >> 12) & 511];
}
int main(void) {
    u64 kernel = pmm_alloc();
    tweak_memset(arch_page_pointer(kernel, 0), 0, 4096);
    arch_paging_init(kernel);
    arch_paging_use_hhdm();
    budget = 0;
    CHECK(arch_user_pml4_new() == 0 && live == 1);
    budget = -1;
    const u64 flags = TWEAK_VMM_USER | TWEAK_VMM_WRITE | TWEAK_VMM_NX;
    /* Failure at each intermediate table allocation, then balanced destruction. */
    for (int fail = 0; fail < 3; fail++) {
        u32 charge = 0;
        arch_user_charge(&charge);
        u64 root = arch_user_pml4_new(), data = pmm_alloc();
        budget = fail;
        CHECK(arch_user_map4k(root, 0x400000, data, flags) != 0);
        CHECK(arch_user_accessible(root, 0x400000, 1, 0) != 0);
        CHECK(arch_user_as_destroy(root) == charge);
        pmm_free(data);
        CHECK(live == 1);
        budget = -1;
    }
    arch_user_charge(0);
    u64 root = arch_user_pml4_new(), a = pmm_alloc(), b = pmm_alloc();
    CHECK(arch_user_map4k(0, 0x400000, a, flags) != 0);
    CHECK(arch_user_map4k(root, 0, a, flags) != 0);
    CHECK(arch_user_map4k(root, 0x400001, a, flags) != 0);
    CHECK(arch_user_map4k(root, TWEAK_KERNEL_VMA, a, flags) != 0);
    CHECK(arch_user_map4k(root, TWEAK_USER_LIMIT, a, flags) != 0);
    CHECK(arch_user_map4k(root, 0x400000, a, flags & ~TWEAK_VMM_NX) != 0);
    CHECK(arch_user_map4k(root, 0x400000, a, flags | TWEAK_VMM_PS) != 0);
    CHECK(arch_user_map4k(root, 0x400000, a, flags) == 0);
    CHECK(arch_user_map4k(root, 0x400000, b, flags) != 0);
    CHECK((*leaf(root, 0x400000) & 0x000FFFFFFFFFF000ULL) == a);
    CHECK(arch_user_map4k(root, 0x401000, b, flags) == 0);
    CHECK(arch_user_protect(root, 0x400000, 12288, TWEAK_VMM_USER) != 0);
    CHECK(arch_user_accessible(root, 0x400000, 8192, 1) == 0);
    CHECK(arch_user_protect(root, 0x400001, 4096, TWEAK_VMM_USER) != 0);
    CHECK(arch_user_protect(root, 0x400000, 4095, TWEAK_VMM_USER) != 0);
    CHECK(arch_user_protect(root, 0x400000, 0, TWEAK_VMM_USER) != 0);
    CHECK(arch_user_protect(root, 0x400000, 8192, TWEAK_VMM_USER | TWEAK_VMM_WRITE) != 0);
    CHECK(arch_user_protect(root, 0x400000, 8192, TWEAK_VMM_USER) == 0);
    CHECK(arch_user_accessible(root, 0x400000, 8192, 1) != 0);
    CHECK(arch_user_accessible(root, 0x400000, 8192, 0) == 0);
    CHECK(!(*leaf(root, 0x400000) & TWEAK_VMM_NX) && !(*leaf(root, 0x401000) & TWEAK_VMM_NX));
    CHECK(arch_user_protect(root, 0x400000, 8192, flags) == 0);
    CHECK(arch_user_accessible(root, 0x400000, 8192, 1) == 0);
    u64 freed = 0;
    CHECK(arch_user_unmap4k(root, 0x400000, &freed) == 0 && freed == a);
    pmm_free(freed);
    CHECK(arch_user_unmap4k(root, 0x400000, &freed) != 0);
    CHECK(arch_user_accessible(root, 0x400000, 1, 0) != 0);
    CHECK(arch_user_as_destroy(root) == 5 && live == 1);
    CHECK(arch_user_accessible(0, 0x400000, 1, 0) != 0);
    /* Real host addresses permit testing both copies after the real page walk. */
    char *buf = aligned_alloc(4096, 8192);
    CHECK(buf != 0);
    if (!buf) return 1;
    tweak_memset(buf, 'Q', 8192);
    root = arch_user_pml4_new(); a = pmm_alloc(); b = pmm_alloc();
    u64 va = (u64)(uptr)buf;
    CHECK(arch_user_map4k(root, va, a, flags) == 0);
    CHECK(arch_user_map4k(root, va + 4096, b, flags) == 0);
    current = root;
    char out[4] = {0};
    CHECK(copy_from_user(root, out, va + 4094, 4) == 0 && out[0] == 'Q' && out[3] == 'Q');
    CHECK(copy_to_user(root, va + 4094, "test", 4) == 0 && buf[4094] == 't' && buf[4097] == 't');
    CHECK(arch_user_protect(root, va + 4096, 4096, TWEAK_VMM_USER | TWEAK_VMM_NX) == 0);
    CHECK(copy_to_user(root, va + 4094, "FAIL", 4) != 0 && buf[4094] == 't');
    CHECK(copy_from_user(root, out, TWEAK_KERNEL_VMA, 4) != 0);
    CHECK(copy_from_user(root, out, (u64)-2, 4) != 0);
    CHECK(copy_from_user(root, out, va, 0) != 0);
    CHECK(copy_to_user(root, va, 0, 1) != 0);
    CHECK(copy_from_user(root, 0, va, 1) != 0);
    current = kernel;
    CHECK(copy_to_user(root, va, "bad", 3) != 0 && buf[0] == 'Q');
    CHECK(arch_user_as_destroy(root) == 6 && live == 1);
    free(buf);

    /* M7 cache modes: WC -> PAT bit (7) in a 4 KiB leaf, UC -> PCD|PWT, never
     * both; a WC device leaf unmaps (bit 7 is PAT there, not PS) and is not
     * freed by address-space teardown (it owns no frame). */
    {
        u64 r = arch_user_pml4_new(), dev = pmm_alloc(), dev2 = pmm_alloc();
        CHECK(arch_user_map4k(r, 0x600000, dev, flags | TWEAK_VMM_WC) == 0);
        u64 e = *leaf(r, 0x600000);
        CHECK((e & (1ULL << 7)) && !(e & (1ULL << 3)) && !(e & (1ULL << 4)) && !(e & TWEAK_VMM_CACHE_MASK));
        CHECK(arch_user_map4k(r, 0x601000, dev2, flags | TWEAK_VMM_UC) == 0);
        e = *leaf(r, 0x601000);
        CHECK(!(e & (1ULL << 7)) && (e & (1ULL << 3)) && (e & (1ULL << 4)));
        CHECK(arch_user_map4k(r, 0x602000, dev2, flags | TWEAK_VMM_CACHE_MASK) != 0);
        CHECK(arch_user_map4k(r, 0x603000, dev2, TWEAK_VMM_NX | TWEAK_VMM_WC) != 0);
        CHECK(arch_user_accessible(r, 0x600000, 8192, 1) == 0);
        u64 got = 0;
        CHECK(arch_user_unmap4k(r, 0x600000, &got) == 0 && got == dev);
        CHECK(arch_user_map4k(r, 0x600000, dev, flags | TWEAK_VMM_WC) == 0);
        /* Teardown frees the 4 table pages and the root, not dev or dev2. */
        CHECK(arch_user_as_destroy(r) == 4 && used[dev / 4096] && used[dev2 / 4096]);
        pmm_free(dev);
        pmm_free(dev2);
        CHECK(live == 1);
        u64 k = pmm_alloc();
        CHECK(arch_map4k(TWEAK_MMIO_BASE, k, TWEAK_VMM_WRITE | TWEAK_VMM_UC) == 0);
        u64 kf = 0;
        CHECK(arch_translate(TWEAK_MMIO_BASE, 0, &kf) == 0 && (kf & (1ULL << 4)) && (kf & (1ULL << 3)));
        CHECK(arch_unmap4k(TWEAK_MMIO_BASE) == 0);
        pmm_free(k);
    }
    printf("M3 paging/copy: %d passed, %d failed\n", passed, failed);
    return failed != 0;
}

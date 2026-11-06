#include "tweak/pmm.h"
#include "tweak/layout.h"
#include "tweak/panic.h"
#include "tweak/string.h"

#define PMM_PAGES (TWEAK_PMM_MAX_PHYS / TWEAK_PAGE_SIZE)
#define PMM_BITMAP_BYTES (PMM_PAGES / 8)

static u8 g_bitmap[PMM_BITMAP_BYTES];
static u64 g_free_pages;
static u64 g_usable_pages;
static u64 g_hint;
static int g_ready;

static int bit_test(u64 page) {
    return (g_bitmap[page / 8] >> (page % 8)) & 1;
}

static void bit_set(u64 page) {
    g_bitmap[page / 8] |= (u8)(1u << (page % 8));
}

static void bit_clear(u64 page) {
    g_bitmap[page / 8] &= (u8) ~(1u << (page % 8));
}

static void mark_used(u64 page) {
    if (page >= PMM_PAGES) {
        return;
    }
    if (!bit_test(page)) {
        bit_set(page);
        if (g_free_pages) {
            g_free_pages--;
        }
    }
}

void pmm_init(const PhysRegion *regions, u32 count) {
    tweak_memset(g_bitmap, 0xFF, sizeof(g_bitmap));
    g_free_pages = 0;
    g_usable_pages = 0;
    g_hint = 0;
    for (u32 i = 0; i < count; i++) {
        if (regions[i].kind != TWEAK_MEM_USABLE || regions[i].length == 0) {
            continue;
        }
        u64 base = regions[i].base & ~(TWEAK_PAGE_SIZE - 1);
        u64 end = regions[i].base + regions[i].length;
        if (end > TWEAK_PMM_MAX_PHYS) {
            end = TWEAK_PMM_MAX_PHYS;
        }
        for (u64 addr = base; addr + TWEAK_PAGE_SIZE <= end; addr += TWEAK_PAGE_SIZE) {
            u64 page = addr / TWEAK_PAGE_SIZE;
            if (bit_test(page)) {
                bit_clear(page);
                g_free_pages++;
                g_usable_pages++;
            }
        }
    }
    g_ready = 1;
    pmm_reserve(0, 0x100000);
}

void pmm_reserve(u64 base, u64 length) {
    if (!g_ready || length == 0) {
        return;
    }
    u64 start = base & ~(TWEAK_PAGE_SIZE - 1);
    u64 end = base + length;
    if (end < base) {
        end = TWEAK_PMM_MAX_PHYS;
    }
    end = (end + TWEAK_PAGE_SIZE - 1) & ~(TWEAK_PAGE_SIZE - 1);
    if (end > TWEAK_PMM_MAX_PHYS) {
        end = TWEAK_PMM_MAX_PHYS;
    }
    for (u64 addr = start; addr < end; addr += TWEAK_PAGE_SIZE) {
        mark_used(addr / TWEAK_PAGE_SIZE);
    }
}

u64 pmm_alloc(void) {
    if (!g_ready || g_free_pages == 0) {
        return 0;
    }
    for (u64 n = 0; n < PMM_PAGES; n++) {
        u64 page = (g_hint + n) % PMM_PAGES;
        if (!bit_test(page)) {
            bit_set(page);
            g_free_pages--;
            g_hint = (page + 1) % PMM_PAGES;
            return page * TWEAK_PAGE_SIZE;
        }
    }
    return 0;
}

/* `n` physically contiguous pages (0.18.1, for device DMA), or 0. */
u64 pmm_alloc_contig(u64 n) {
    if (!g_ready || n == 0 || g_free_pages < n) {
        return 0;
    }
    u64 run = 0;
    for (u64 page = 256; page < PMM_PAGES; page++) { /* above 1 MiB */
        run = bit_test(page) ? 0 : run + 1;
        if (run == n) {
            const u64 first = page + 1 - n;
            for (u64 i = first; i <= page; i++) {
                bit_set(i);
            }
            g_free_pages -= n;
            return first * TWEAK_PAGE_SIZE;
        }
    }
    return 0;
}

void pmm_free(u64 phys) {
    if ((phys & (TWEAK_PAGE_SIZE - 1)) != 0 || phys == 0 || phys >= TWEAK_PMM_MAX_PHYS) {
        panic("pmm_free: bad address");
    }
    u64 page = phys / TWEAK_PAGE_SIZE;
    if (!bit_test(page)) {
        panic("pmm_free: double free");
    }
    bit_clear(page);
    g_free_pages++;
    if (page < g_hint) {
        g_hint = page;
    }
}

u64 pmm_free_pages(void) {
    return g_free_pages;
}

u64 pmm_usable_pages(void) {
    return g_usable_pages;
}

int pmm_self_test(void) {
    u64 before = g_free_pages;
    u64 a = pmm_alloc();
    u64 b = pmm_alloc();
    if (a == 0 || b == 0 || a == b) {
        return -1;
    }
    if ((a | b) & (TWEAK_PAGE_SIZE - 1)) {
        return -2;
    }
    pmm_free(a);
    u64 c = pmm_alloc();
    if (c != a) {
        return -3;
    }
    pmm_free(b);
    pmm_free(c);
    if (g_free_pages != before) {
        return -4;
    }
    u64 d = pmm_alloc();
    pmm_free(d);
    pmm_reserve(d, TWEAK_PAGE_SIZE);
    u64 e = pmm_alloc();
    if (e == d || e == 0) {
        return -5;
    }
    pmm_free(e);
    return 0;
}

#include "tweak/pmm.h"
#include "tweak/layout.h"
#include "tweak/panic.h"
#include "tweak/string.h"
#include "tweak/vmm.h"

#define PMM_PAGES (TWEAK_PMM_MAX_PHYS / TWEAK_PAGE_SIZE)
#define PMM_BITMAP_BYTES (PMM_PAGES / 8)

static u8 g_bitmap[PMM_BITMAP_BYTES];
static u64 g_free_pages;
static u64 g_usable_pages;
static u64 g_hint;
static int g_ready;

static void hi_reserve(u64 base, u64 end);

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
    if (base + length > TWEAK_PMM_MAX_PHYS && base + length > base) {
        hi_reserve(base, (base + length + TWEAK_PAGE_SIZE - 1) & ~(TWEAK_PAGE_SIZE - 1));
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

static u64 low_alloc(void) {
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

static void hi_free(u64 phys);
static u64 hi_alloc(void);

void pmm_free(u64 phys) {
    if (phys >= TWEAK_PMM_MAX_PHYS && (phys & (TWEAK_PAGE_SIZE - 1)) == 0) {
        hi_free(phys);
        return;
    }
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

/* ---------------------------------------------------------------- above 4 GiB
 *
 * RAM above TWEAK_PMM_MAX_PHYS has its own bitmap (1 = used), sized at boot
 * from the memory map and carved out of the first high region big enough to
 * hold it. It is read and written through the HHDM, so it exists only once
 * vmm_init has mapped high RAM. Allocation prefers high pages: low memory
 * stays free for anything that needs 32-bit physical addresses. */

static u64 *g_hi;
static u64 g_hi_pages;
static u64 g_hi_free;
static u64 g_hi_usable;
static u64 g_hi_hint;

static int hi_test(u64 i) {
    return (int)((g_hi[i / 64] >> (i % 64)) & 1);
}

static void hi_set(u64 i) {
    g_hi[i / 64] |= 1ULL << (i % 64);
}

static void hi_clear(u64 i) {
    g_hi[i / 64] &= ~(1ULL << (i % 64));
}

static void hi_reserve(u64 base, u64 end) {
    if (!g_hi || end <= TWEAK_PMM_MAX_PHYS) {
        return;
    }
    if (base < TWEAK_PMM_MAX_PHYS) {
        base = TWEAK_PMM_MAX_PHYS;
    }
    u64 limit = TWEAK_PMM_MAX_PHYS + g_hi_pages * TWEAK_PAGE_SIZE;
    if (end > limit) {
        end = limit;
    }
    for (u64 a = base & ~(TWEAK_PAGE_SIZE - 1); a < end; a += TWEAK_PAGE_SIZE) {
        u64 i = (a - TWEAK_PMM_MAX_PHYS) / TWEAK_PAGE_SIZE;
        if (!hi_test(i)) {
            hi_set(i);
            g_hi_free--;
        }
    }
}

int pmm_init_high(const PhysRegion *regions, u32 count, u64 mapped_end) {
    u64 top = TWEAK_PMM_MAX_PHYS;
    for (u32 i = 0; i < count; i++) {
        u64 end = regions[i].base + regions[i].length;
        if (regions[i].kind == TWEAK_MEM_USABLE && end > top) {
            top = end;
        }
    }
    if (top > mapped_end) {
        top = mapped_end;
    }
    top &= ~(TWEAK_PAGE_SIZE - 1);
    if (top <= TWEAK_PMM_MAX_PHYS) {
        return 0;
    }
    u64 pages = (top - TWEAK_PMM_MAX_PHYS) / TWEAK_PAGE_SIZE;
    u64 words = (pages + 63) / 64;
    u64 bytes = (words * 8 + TWEAK_PAGE_SIZE - 1) & ~(TWEAK_PAGE_SIZE - 1);
    u64 home = 0;
    for (u32 i = 0; i < count && !home; i++) {
        const PhysRegion *r = &regions[i];
        u64 b = (r->base + TWEAK_PAGE_SIZE - 1) & ~(TWEAK_PAGE_SIZE - 1);
        u64 e = (r->base + r->length) & ~(TWEAK_PAGE_SIZE - 1);
        if (r->kind == TWEAK_MEM_USABLE && b >= TWEAK_PMM_MAX_PHYS && e <= top && e > b && e - b >= bytes) {
            home = b;
        }
    }
    if (!home) {
        return -1;
    }
    g_hi = (u64 *)(uptr)vmm_hhdm(home);
    g_hi_pages = pages;
    for (u64 w = 0; w < words; w++) {
        g_hi[w] = ~0ULL;
    }
    g_hi_free = 0;
    g_hi_usable = 0;
    for (u32 i = 0; i < count; i++) {
        const PhysRegion *r = &regions[i];
        if (r->kind != TWEAK_MEM_USABLE) {
            continue;
        }
        u64 b = (r->base + TWEAK_PAGE_SIZE - 1) & ~(TWEAK_PAGE_SIZE - 1);
        u64 e = (r->base + r->length) & ~(TWEAK_PAGE_SIZE - 1);
        if (b < TWEAK_PMM_MAX_PHYS) {
            b = TWEAK_PMM_MAX_PHYS;
        }
        if (e > top) {
            e = top;
        }
        for (u64 a = b; a < e; a += TWEAK_PAGE_SIZE) {
            u64 idx = (a - TWEAK_PMM_MAX_PHYS) / TWEAK_PAGE_SIZE;
            if (hi_test(idx)) {
                hi_clear(idx);
                g_hi_free++;
                g_hi_usable++;
            }
        }
    }
    g_hi_hint = 0;
    hi_reserve(home, home + bytes);
    return 0;
}

static u64 hi_alloc(void) {
    if (!g_hi || g_hi_free == 0) {
        return 0;
    }
    u64 words = (g_hi_pages + 63) / 64;
    for (u64 n = 0; n <= words; n++) {
        u64 w = (g_hi_hint / 64 + n) % words;
        u64 v = g_hi[w];
        if (v == ~0ULL) {
            continue;
        }
        u64 bit = (u64)__builtin_ctzll(~v);
        u64 i = w * 64 + bit;
        if (i >= g_hi_pages) {
            continue;
        }
        hi_set(i);
        g_hi_free--;
        g_hi_hint = i + 1 < g_hi_pages ? i + 1 : 0;
        return TWEAK_PMM_MAX_PHYS + i * TWEAK_PAGE_SIZE;
    }
    return 0;
}

static void hi_free(u64 phys) {
    if (!g_hi || phys >= TWEAK_PMM_MAX_PHYS + g_hi_pages * TWEAK_PAGE_SIZE) {
        panic("pmm_free: bad address");
    }
    u64 i = (phys - TWEAK_PMM_MAX_PHYS) / TWEAK_PAGE_SIZE;
    if (!hi_test(i)) {
        panic("pmm_free: double free");
    }
    hi_clear(i);
    g_hi_free++;
    if (i < g_hi_hint) {
        g_hi_hint = i;
    }
}

u64 pmm_alloc(void) {
    u64 p = hi_alloc();
    return p ? p : low_alloc();
}

/* A physically contiguous run of `pages` pages aligned to `align` pages
 * (a power of two), from high memory first. Freed page by page. */
u64 pmm_alloc_contig(u64 pages, u64 align) {
    if (pages == 0 || align == 0 || (align & (align - 1))) {
        return 0;
    }
    if (g_hi && g_hi_free >= pages) {
        for (u64 i = 0; i + pages <= g_hi_pages; i += align) {
            u64 n = 0;
            while (n < pages && !hi_test(i + n)) {
                n++;
            }
            if (n == pages) {
                for (u64 k = 0; k < pages; k++) {
                    hi_set(i + k);
                }
                g_hi_free -= pages;
                return TWEAK_PMM_MAX_PHYS + i * TWEAK_PAGE_SIZE;
            }
            /* Skip past the used page that broke the run. */
            i = ((i + n) / align) * align;
        }
    }
    if (g_ready && g_free_pages >= pages) {
        for (u64 i = 256; i + pages <= PMM_PAGES; i += align) {
            u64 n = 0;
            while (n < pages && !bit_test(i + n)) {
                n++;
            }
            if (n == pages) {
                for (u64 k = 0; k < pages; k++) {
                    bit_set(i + k);
                }
                g_free_pages -= pages;
                return i * TWEAK_PAGE_SIZE;
            }
            i = ((i + n) / align) * align;
        }
    }
    return 0;
}

u64 pmm_alloc_low(void) {
    return low_alloc();
}

u64 pmm_high_free_pages(void) {
    return g_hi_free;
}

u64 pmm_high_usable_pages(void) {
    return g_hi_usable;
}

u64 pmm_free_pages(void) {
    return g_free_pages + g_hi_free;
}

u64 pmm_usable_pages(void) {
    return g_usable_pages + g_hi_usable;
}

int pmm_high_self_test(void) {
    if (!g_hi) {
        return 1; /* no RAM above 4 GiB: nothing to test */
    }
    u64 before = g_hi_free;
    u64 a = hi_alloc();
    if (a < TWEAK_PMM_MAX_PHYS) {
        return -1;
    }
    volatile u64 *p = (volatile u64 *)(uptr)vmm_hhdm(a);
    p[0] = 0x4849474852414D21ULL;
    p[511] = a;
    if (p[0] != 0x4849474852414D21ULL || p[511] != a) {
        return -2;
    }
    pmm_free(a);
    if (g_hi_free != before || hi_alloc() != a) {
        return -3;
    }
    pmm_free(a);
    return 0;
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

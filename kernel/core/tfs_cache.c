/* TweakFS read cache pages (kernel build only; host tests keep tfs.c's heap
 * defaults). With plenty of free memory the cache grows to 512 MiB of
 * physical pages, reached through the direct map; otherwise it is the 8 MiB
 * of kernel heap it always was. */
#include "tweak/heap.h"
#include "tweak/layout.h"
#include "tweak/pmm.h"
#include "tweak/tfs.h"

#define TFS_CACHE_HEAP_BLOCKS 2048u      /* 8 MiB: the cache before 0.20.3 */
#define TFS_CACHE_MAX_BLOCKS 131072u     /* 512 MiB */
#define TFS_CACHE_RESERVE_PAGES 131072u  /* keep 512 MiB free for programs */

static u32 g_heap_pages; /* cache pages taken from the kernel heap */

u32 tfs_cache_blocks(void) {
    u64 free = pmm_free_pages();
    if (free <= TFS_CACHE_RESERVE_PAGES + TFS_CACHE_HEAP_BLOCKS) {
        return TFS_CACHE_HEAP_BLOCKS;
    }
    u64 n = (free - TFS_CACHE_RESERVE_PAGES) / 2u;
    if (n < TFS_CACHE_HEAP_BLOCKS) {
        n = TFS_CACHE_HEAP_BLOCKS;
    }
    return n > TFS_CACHE_MAX_BLOCKS ? TFS_CACHE_MAX_BLOCKS : (u32)n;
}

void *tfs_cache_page_alloc(void) {
    if (pmm_free_pages() > TFS_CACHE_RESERVE_PAGES) {
        u64 phys = pmm_alloc();
        if (phys && phys < TWEAK_HHDM_SIZE) {
            return (void *)(uptr)(TWEAK_HHDM_BASE + phys);
        }
        if (phys) {
            pmm_free(phys);
        }
    }
    /* Memory is short: the heap, as before, up to its old 8 MiB. */
    if (g_heap_pages >= TFS_CACHE_HEAP_BLOCKS) {
        return 0;
    }
    void *p = kmalloc(TFS_BLOCK);
    if (p) {
        g_heap_pages++;
    }
    return p;
}

void tfs_cache_page_free(void *p) {
    if (!p) {
        return;
    }
    u64 a = (u64)(uptr)p;
    if (a >= TWEAK_HHDM_BASE && a < TWEAK_HHDM_BASE + TWEAK_HHDM_SIZE) {
        pmm_free(a - TWEAK_HHDM_BASE);
    } else {
        kfree(p);
        g_heap_pages--;
    }
}

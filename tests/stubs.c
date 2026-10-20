#include "tweak/panic.h"

#include <stdio.h>
#include <stdlib.h>

void panic_at(const char *file, int line, const char *msg) {
    fprintf(stderr, "host panic at %s:%d: %s\n", file ? file : "?", line, msg ? msg : "");
    abort();
}

/* M7: the HHDM for the host PMM test. Low addresses are not dereferenced by
 * pmm.c; high ones land in a buffer standing in for RAM at 4 GiB. */
#include "tweak/types.h"
#define HOST_HI_PAGES 512u
static unsigned char g_host_hi[HOST_HI_PAGES * 4096u] __attribute__((aligned(4096)));

u64 vmm_hhdm(u64 phys) {
    const u64 base = 4ULL << 30;
    if (phys < base || phys >= base + sizeof(g_host_hi)) {
        fprintf(stderr, "host hhdm: %llx outside the simulated high RAM\n", (unsigned long long)phys);
        abort();
    }
    return (u64)(uptr)(g_host_hi + (phys - base));
}

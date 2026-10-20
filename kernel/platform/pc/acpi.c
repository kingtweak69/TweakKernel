#include "tweak/acpi.h"
#include "tweak/arch.h"
#include "tweak/console.h"
#include "tweak/layout.h"
#include "tweak/string.h"
#include "tweak/vmm.h"

#define MAX_TABLES 64u

typedef struct TWEAK_PACKED {
    char sig[8];
    u8 checksum;
    char oem[6];
    u8 revision;
    u32 rsdt;
    u32 length;
    u64 xsdt;
    u8 xchecksum;
    u8 reserved[3];
} Rsdp;

static const AcpiHeader *g_tables[MAX_TABLES];
static u32 g_count;

int acpi_checksum_ok(const void *p, u32 len) {
    const u8 *b = (const u8 *)p;
    u8 sum = 0;
    for (u32 i = 0; i < len; i++) {
        sum = (u8)(sum + b[i]);
    }
    return sum == 0;
}

/* A kernel pointer to len bytes at phys: the HHDM when it maps them, else a
 * fresh MMIO-window mapping (write-back: firmware tables are memory). */
static const void *phys_view(u64 phys, u64 len) {
    u64 end = phys + len;
    if (end < phys) {
        return 0;
    }
    int mapped = 1;
    for (u64 a = phys & ~0xFFFULL; a < end; a += TWEAK_PAGE_SIZE) {
        u64 got;
        if (arch_translate(TWEAK_HHDM_BASE + a, &got, 0) != 0) {
            mapped = 0;
            break;
        }
    }
    if (mapped) {
        return (const void *)(uptr)(TWEAK_HHDM_BASE + phys);
    }
    u64 v = vmm_map_mmio(phys, len, TWEAK_VMM_UC);
    return v ? (const void *)(uptr)v : 0;
}

static const AcpiHeader *table_at(u64 phys) {
    const AcpiHeader *h = (const AcpiHeader *)phys_view(phys, sizeof(AcpiHeader));
    if (!h || h->length < sizeof(AcpiHeader) || h->length > (16u << 20)) {
        return 0;
    }
    h = (const AcpiHeader *)phys_view(phys, h->length);
    if (!h || !acpi_checksum_ok(h, h->length)) {
        return 0;
    }
    return h;
}

int acpi_init(u64 rsdp_phys) {
    g_count = 0;
    if (!rsdp_phys) {
        klog("acpi: no rsdp\n");
        return -1;
    }
    const Rsdp *r = (const Rsdp *)phys_view(rsdp_phys, sizeof(Rsdp));
    if (!r || tweak_memcmp(r->sig, "RSD PTR ", 8) != 0 || !acpi_checksum_ok(r, 20)) {
        klog("acpi: bad rsdp at %p\n", (void *)rsdp_phys);
        return -1;
    }
    int x = r->revision >= 2 && r->xsdt && r->length >= sizeof(Rsdp) && acpi_checksum_ok(r, r->length);
    const AcpiHeader *root = table_at(x ? r->xsdt : r->rsdt);
    if (!root) {
        klog("acpi: bad %s\n", x ? "xsdt" : "rsdt");
        return -1;
    }
    u32 width = x ? 8 : 4;
    u32 n = (root->length - (u32)sizeof(AcpiHeader)) / width;
    const u8 *entries = (const u8 *)root + sizeof(AcpiHeader);
    char names[MAX_TABLES * 5 + 1];
    u32 at = 0;
    for (u32 i = 0; i < n && g_count < MAX_TABLES; i++) {
        u64 phys = 0;
        tweak_memcpy(&phys, entries + i * width, width);
        const AcpiHeader *t = table_at(phys);
        if (!t) {
            continue;
        }
        g_tables[g_count++] = t;
        tweak_memcpy(names + at, t->sig, 4);
        names[at + 4] = ' ';
        at += 5;
    }
    names[at ? at - 1 : 0] = 0;
    klog("acpi: rev=%u %s=%p oem=%c%c%c%c%c%c tables=%u: %s\n", (unsigned)r->revision, x ? "xsdt" : "rsdt",
         (void *)(x ? r->xsdt : (u64)r->rsdt), r->oem[0], r->oem[1], r->oem[2], r->oem[3], r->oem[4], r->oem[5],
         (unsigned)g_count, names);
    return 0;
}

const AcpiHeader *acpi_find(const char *sig, u32 index) {
    for (u32 i = 0; i < g_count; i++) {
        if (tweak_memcmp(g_tables[i]->sig, sig, 4) == 0 && index-- == 0) {
            return g_tables[i];
        }
    }
    return 0;
}

u32 acpi_table_count(void) {
    return g_count;
}

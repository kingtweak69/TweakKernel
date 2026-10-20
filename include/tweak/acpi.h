#pragma once

#include "tweak/types.h"

/* M7: ACPI static tables (no AML). The RSDP comes from the boot handoff;
 * tables are reached through the HHDM, or mapped read-only-in-practice
 * through the MMIO window when they sit outside it. */
typedef struct TWEAK_PACKED {
    char sig[4];
    u32 length;
    u8 revision;
    u8 checksum;
    char oem[6];
    char oem_table[8];
    u32 oem_revision;
    u32 creator;
    u32 creator_revision;
} AcpiHeader;

/* Generic Address Structure. */
typedef struct TWEAK_PACKED {
    u8 space;
    u8 bit_width;
    u8 bit_offset;
    u8 access;
    u64 address;
} AcpiGas;

int acpi_init(u64 rsdp_phys);
/* The index-th table with this signature whose checksum is valid, or 0. */
const AcpiHeader *acpi_find(const char *sig, u32 index);
u32 acpi_table_count(void);
/* Pure helpers (host-tested). */
int acpi_checksum_ok(const void *p, u32 len);

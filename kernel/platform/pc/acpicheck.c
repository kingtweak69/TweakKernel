#include "tweak/acpi.h"

/* ACPI tables are valid when all their bytes sum to zero (mod 256). */
int acpi_checksum_ok(const void *p, u32 len) {
    const u8 *b = (const u8 *)p;
    u8 sum = 0;
    for (u32 i = 0; i < len; i++) {
        sum = (u8)(sum + b[i]);
    }
    return sum == 0;
}

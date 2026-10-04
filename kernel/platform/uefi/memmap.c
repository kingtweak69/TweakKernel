#include "tweak/uefi_mem.h"
#include "tweak/string.h"

u32 tweak_uefi_kind(u32 efi_type) {
    switch (efi_type) {
    case 3: /* BootServicesCode */
    case 4: /* BootServicesData */
    case 7: /* Conventional */
        return TWEAK_MEM_USABLE;
    case 1: /* LoaderCode */
    case 2: /* LoaderData */
        return TWEAK_MEM_RESERVED;
    case 5: /* RuntimeServicesCode */
    case 6: /* RuntimeServicesData */
        return TWEAK_MEM_FIRMWARE;
    case 9:
        return TWEAK_MEM_ACPI_RECLAIM;
    case 10:
        return TWEAK_MEM_ACPI_NVS;
    case 11:
    case 12:
        return TWEAK_MEM_MMIO;
    case 8:
        return TWEAK_MEM_UNUSABLE;
    default:
        return TWEAK_MEM_RESERVED;
    }
}

const char *tweak_mem_kind_name(u32 kind) {
    switch (kind) {
    case TWEAK_MEM_USABLE:
        return "usable";
    case TWEAK_MEM_RESERVED:
        return "reserved";
    case TWEAK_MEM_ACPI_RECLAIM:
        return "acpi-reclaim";
    case TWEAK_MEM_ACPI_NVS:
        return "acpi-nvs";
    case TWEAK_MEM_MMIO:
        return "mmio";
    case TWEAK_MEM_UNUSABLE:
        return "unusable";
    case TWEAK_MEM_FIRMWARE:
        return "firmware";
    default:
        return "other";
    }
}

u32 tweak_normalize_uefi_map(const void *raw, u64 desc_size, u64 count, PhysRegion *out, u32 cap) {
    if (raw == 0 || desc_size < 40 || out == 0 || cap == 0) {
        return 0;
    }
    const u8 *p = raw;
    u32 n = 0;
    for (u64 i = 0; i < count && n < cap; i++) {
        u32 type = 0;
        u64 phys = 0;
        u64 pages = 0;
        tweak_memcpy(&type, p + 0, sizeof(type));
        tweak_memcpy(&phys, p + 8, sizeof(phys));
        tweak_memcpy(&pages, p + 24, sizeof(pages));
        out[n].base = phys;
        out[n].length = pages * 4096ULL;
        out[n].kind = tweak_uefi_kind(type);
        out[n].efi_type = type;
        n++;
        p += desc_size;
    }
    return n;
}

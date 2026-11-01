#pragma once

#include "tweak/layout.h"
#include "tweak/version.h"
#include "tweak/ventoy.h"

/* Little-endian bytes of the magic are the ASCII string "TWKBOOT1". */
#define TWEAK_HANDOFF_MAGIC 0x31544F4F424B5754ULL
#define TWEAK_HANDOFF_VERSION TWEAK_BOOT_PROTOCOL_VERSION

enum {
    TWEAK_MEM_USABLE = 1,
    TWEAK_MEM_RESERVED = 2,
    TWEAK_MEM_ACPI_RECLAIM = 3,
    TWEAK_MEM_ACPI_NVS = 4,
    TWEAK_MEM_MMIO = 5,
    TWEAK_MEM_UNUSABLE = 6,
    TWEAK_MEM_FIRMWARE = 7
};

enum {
    TWEAK_RESERVE_KERNEL = 1,
    TWEAK_RESERVE_PAGETABLE = 2,
    TWEAK_RESERVE_HANDOFF = 3,
    TWEAK_RESERVE_FRAMEBUFFER = 4
};

/* Byte order in memory, as UEFI's GOP reports it: RGB stores red in the
 * lowest byte (a little-endian u32 pixel reads 0x00BBGGRR); BGR stores blue
 * there (the pixel reads 0x00RRGGBB). */
enum {
    TWEAK_FB_RGB = 0,
    TWEAK_FB_BGR = 1,
    TWEAK_FB_BITMASK = 2,
    TWEAK_FB_NONE = 0xFFFFFFFFu
};

#define TWEAK_MAX_MEM_REGIONS 128u
#define TWEAK_MAX_RESERVES 48u
#define TWEAK_MAX_SEGMENTS 8u

typedef struct {
    u64 base;
    u64 length;
    u32 kind;
    u32 efi_type;
} PhysRegion;

typedef struct {
    u64 base;
    u64 length;
    u32 tag;
    u32 pad;
} PhysReserve;

typedef struct {
    u64 base;
    u64 size;
    u32 width;
    u32 height;
    u32 pixels_per_scanline;
    u32 format;
} FbInfo;

typedef struct {
    u64 vaddr;
    u64 paddr;
    u64 memsz;
    u64 flags;
} LoadedSegment;

/* Passed from the UEFI loader to the kernel. Pointers are physical and are
 * valid through the M0 identity map of the first 4 GiB. This is not a Linux
 * boot_params blob and not the Multiboot information structure.
 */
typedef struct {
    u64 magic;
    u32 version;
    u32 flags;
    u64 pml4_phys;
    u64 kernel_entry;
    u64 kernel_phys_lo;
    u64 kernel_phys_hi;
    u64 hhdm_base;
    u64 rsdp_phys;
    u32 mem_count;
    u32 reserve_count;
    u32 segment_count;
    u32 firmware_revision;
    char firmware_vendor[64];
    FbInfo fb;
    PhysRegion mem[TWEAK_MAX_MEM_REGIONS];
    PhysReserve reserve[TWEAK_MAX_RESERVES];
    LoadedSegment segments[TWEAK_MAX_SEGMENTS];
    TweakVentoy vtoy; /* v2: booted by Ventoy from an image file */
} TweakHandoff;

#pragma once

#include "tweak/types.h"

/* Booting from a Ventoy stick (TweakKernel 0.16.3).
 *
 * Ventoy boots an image file on its exFAT/NTFS partition. In normal mode its
 * UEFI part publishes the UEFI variable "VentoyOsParam" (vendor GUID
 * VENTOY_GUID): a 512-byte block naming the Ventoy disk and pointing at a
 * list of regions, which says where each run of the image's sectors lies on
 * that disk. The loader copies both into the handoff; the kernel finds the
 * disk (Ventoy's GUID at offset 0x180 of its first sector) and serves the
 * image as a block device of its own, so a disk image inside a file on the
 * Ventoy stick is a disk to TweakKernel. Layouts follow Ventoy's
 * Ventoy.h (packed). */

#define VTOY_GUID_BYTES {0x20, 0x20, 0x77, 0x77, 0x77, 0x2e, 0x76, 0x65, 0x6e, 0x74, 0x6f, 0x79, 0x2e, 0x6e, 0x65, 0x74}
#define VTOY_OS_PARAM_SIZE 512u
#define VTOY_DISK_GUID_OFFSET 0x180u /* in the Ventoy disk's first sector */
#define VTOY_MAX_REGIONS 512u

typedef struct __attribute__((packed)) {
    u32 image_sector_count;
    u32 image_start_sector;
    u64 disk_start_sector;
} VtoyRegion;

#define VTOY_MODE_DISK 1u /* normal mode: the image's sectors on the Ventoy disk */
#define VTOY_MODE_RAM 2u  /* memdisk mode: a copy of the image in memory */

/* What the loader hands over (TweakHandoff.vtoy). */
typedef struct {
    u32 present;            /* VTOY_MODE_*, 0 when not booted by Ventoy */
    u32 region_count;
    u32 image_sector_size; /* bytes, from the location data */
    u32 disk_sector_size;
    u8 disk_guid[16];
    u64 disk_size;          /* bytes */
    u64 image_size;         /* bytes */
    u64 regions_phys;       /* VtoyRegion[region_count], below 4 GiB */
    char image_path[128];   /* UTF-8, for messages */
    u64 ram_phys;           /* VTOY_MODE_RAM: the copy, page-aligned */
    u64 ram_size;
} TweakVentoy;

/* Checks a VentoyOsParam block (GUID and checksum) and the location data it
 * points to, and fills `out` (regions_phys left 0, for the caller to set
 * where it copies the regions). Returns 0, or a negative reason. */
int vtoy_parse(const u8 *param, u32 param_len, const u8 *location, u32 location_len, TweakVentoy *out,
               const VtoyRegion **regions);
/* The disk sector holding byte offset `image_byte` of the image, or ~0 when
 * no region covers it. */
u64 vtoy_disk_sector(const TweakVentoy *v, const VtoyRegion *regions, u64 image_byte);
/* Kernel: registers the image as block device "vtoy0" when its Ventoy disk
 * is among the block devices. 1 attached, 0 no Ventoy boot, -1 not found. */
int ventoy_attach(const TweakVentoy *v);

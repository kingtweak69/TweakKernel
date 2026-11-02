#pragma once

#include "tweak/fat.h"

/* Partition discovery (M7): GPT (CRC-checked), then MBR, then a whole-disk
 * ("superfloppy") volume. Pure code over the same sector callback as FAT.
 * Only the geometry is reported; the caller decides what to mount. */

#define PART_MAX 16u
#define PART_GPT 1u
#define PART_MBR 2u
#define PART_WHOLE 3u

typedef struct {
    u64 lba;
    u64 sectors;
    u32 scheme;
    u32 index;     /* 1-based partition number within its table */
    u8 type[16];   /* GPT type GUID (on-disk byte order); MBR: type[0] = id */
} PartInfo;

/* Returns the number of partitions written (0..cap), or FAT_E_IO. */
int part_scan(FatReadFn read, void *ctx, u64 disk_sectors, PartInfo *out, u32 cap);
u32 part_crc32(const void *data, u64 len);

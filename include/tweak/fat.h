#pragma once

#include "tweak/types.h"

/* Read-only FAT12/16/32 with long file names (M7).
 *
 * Pure code over a sector-read callback, so the host suite runs it on byte
 * arrays and the kernel runs it on an NVMe namespace. Lookups are
 * case-insensitive for ASCII, like Windows; both '\' and '/' separate path
 * components. Everything read from the disk is untrusted: cluster numbers,
 * chain lengths, directory sizes and BPB fields are bounds checked, and a
 * chain that loops or leaves the volume is reported as corruption.
 *
 * Concurrency: UP, non-preemptible. Each FatVol owns one sector scratch
 * buffer; SMP needs a per-volume lock across fat_lookup/fat_read.
 */

#define FAT_SECTOR 512u
#define FAT_NAME_MAX 255u
#define FAT_PATH_MAX 260u

/* Reads count 512-byte sectors starting at lba. Returns 0 on success. */
typedef int (*FatReadFn)(void *ctx, u64 lba, u32 count, void *buf);

enum {
    FAT_OK = 0,
    FAT_E_NOENT = -1,   /* a path component does not exist */
    FAT_E_PATH = -2,    /* empty/too long component, or a file used as a directory */
    FAT_E_IO = -3,      /* the read callback failed */
    FAT_E_CORRUPT = -4, /* the volume contradicts itself */
    FAT_E_NOTFAT = -5,  /* mount: not a FAT boot sector */
};

typedef struct {
    FatReadFn read;
    void *ctx;
    u64 base;        /* partition start LBA */
    u64 sectors;     /* partition length */
    u32 type;        /* 12, 16 or 32 */
    u32 spc;         /* sectors per cluster */
    u64 fat_lba;     /* absolute LBA of the first FAT */
    u64 root_lba;    /* FAT12/16 fixed root directory */
    u32 root_sectors;
    u32 root_cluster; /* FAT32 */
    u64 data_lba;
    u32 clusters;    /* count of data clusters (valid: 2 .. clusters+1) */
    char label[12];
    u8 scratch[FAT_SECTOR];
    u64 scratch_lba; /* ~0 when empty */
} FatVol;

typedef struct {
    u32 first_cluster; /* 0 for an empty file, or the fixed FAT12/16 root */
    u32 attr;
    u64 size;          /* bytes; directories report 0 */
    int is_dir;
    int fixed_root;
    /* Sequential-read cursor: cluster holding byte offset cur_index*cluster. */
    u32 cur_cluster;
    u64 cur_index;
} FatNode;

#define FAT_ATTR_RO 0x01u
#define FAT_ATTR_HIDDEN 0x02u
#define FAT_ATTR_SYSTEM 0x04u
#define FAT_ATTR_LABEL 0x08u
#define FAT_ATTR_DIR 0x10u
#define FAT_ATTR_ARCHIVE 0x20u
#define FAT_ATTR_LFN 0x0Fu

int fat_mount(FatVol *v, FatReadFn read, void *ctx, u64 base, u64 sectors);
/* Resolves path (relative to the volume root) to a node. */
int fat_lookup(FatVol *v, const char *path, u64 len, FatNode *out);
/* Reads up to len bytes at off. Returns bytes read (0 at/after EOF) or FAT_E_*. */
i64 fat_read(FatVol *v, FatNode *n, u64 off, void *buf, u64 len);
/* Enumerates directory entry `index` (0-based, skipping deleted/LFN/label
 * entries). Writes the long (or 8.3) name as UTF-8-free ASCII/raw bytes.
 * Returns 1 with *out filled, 0 past the end, or FAT_E_*. */
int fat_readdir(FatVol *v, const FatNode *dir, u32 index, FatNode *out, char *name, u32 cap);

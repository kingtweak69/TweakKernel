#include "tweak/part.h"

#include "tweak/string.h"

/* GPT/MBR scanning. Every table field is untrusted: entry counts and sizes
 * are bounded, both CRCs must match, and partitions must lie inside the
 * disk. A GPT that fails validation falls back to its MBR, as firmware does
 * for a corrupt primary header when no backup is consulted. */

#define SECTOR 512u
#define GPT_ENTRIES_MAX 256u

static u32 rd32(const u8 *p) {
    return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24);
}
static u64 rd64(const u8 *p) {
    return (u64)rd32(p) | ((u64)rd32(p + 4) << 32);
}

u32 part_crc32(const void *data, u64 len) {
    const u8 *p = data;
    u32 c = 0xFFFFFFFFu;
    for (u64 i = 0; i < len; i++) {
        c ^= p[i];
        for (int k = 0; k < 8; k++) {
            c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1)));
        }
    }
    return ~c;
}

static int is_zero(const u8 *p, u32 n) {
    for (u32 i = 0; i < n; i++) {
        if (p[i]) {
            return 0;
        }
    }
    return 1;
}

static int scan_gpt(FatReadFn read, void *ctx, u64 disk, PartInfo *out, u32 cap) {
    u8 h[SECTOR];
    if (read(ctx, 1, 1, h) != 0) {
        return FAT_E_IO;
    }
    if (tweak_memcmp(h, "EFI PART", 8) != 0) {
        return -1;
    }
    u32 hsize = rd32(h + 12);
    if (hsize < 92 || hsize > SECTOR) {
        return -1;
    }
    u32 want = rd32(h + 16);
    h[16] = h[17] = h[18] = h[19] = 0;
    if (part_crc32(h, hsize) != want) {
        return -1;
    }
    u64 first_usable = rd64(h + 40);
    u64 last_usable = rd64(h + 48);
    u64 entries = rd64(h + 72);
    u32 count = rd32(h + 80);
    u32 esize = rd32(h + 84);
    u32 ecrc = rd32(h + 88);
    if (count == 0 || count > GPT_ENTRIES_MAX || esize < 128 || esize > SECTOR || (SECTOR % esize) != 0 ||
        entries < 2 || last_usable < first_usable || (disk && last_usable >= disk)) {
        return -1;
    }
    u64 bytes = (u64)count * esize;
    u64 sectors = (bytes + SECTOR - 1) / SECTOR;
    u32 crc = 0xFFFFFFFFu;
    u32 n = 0;
    u8 s[SECTOR];
    u64 seen = 0;
    for (u64 i = 0; i < sectors; i++) {
        if (read(ctx, entries + i, 1, s) != 0) {
            return FAT_E_IO;
        }
        /* Incremental CRC over exactly count*esize bytes. */
        u64 take = bytes - seen < SECTOR ? bytes - seen : SECTOR;
        for (u64 b = 0; b < take; b++) {
            crc ^= s[b];
            for (int k = 0; k < 8; k++) {
                crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1)));
            }
        }
        for (u32 off = 0; off + esize <= take; off += esize) {
            const u8 *e = s + off;
            u32 index = (u32)((seen + off) / esize) + 1;
            if (is_zero(e, 16)) {
                continue;
            }
            u64 lo = rd64(e + 32);
            u64 hi = rd64(e + 40);
            if (hi < lo || lo < first_usable || hi > last_usable || n >= cap) {
                continue;
            }
            out[n].lba = lo;
            out[n].sectors = hi - lo + 1;
            out[n].scheme = PART_GPT;
            out[n].index = index;
            tweak_memcpy(out[n].type, e, 16);
            n++;
        }
        seen += take;
    }
    if (~crc != ecrc) {
        return -1;
    }
    return (int)n;
}

static int fat_type(u8 t) {
    return t == 0x01 || t == 0x04 || t == 0x06 || t == 0x0B || t == 0x0C || t == 0x0E || t == 0xEF;
}

int part_scan(FatReadFn read, void *ctx, u64 disk, PartInfo *out, u32 cap) {
    u8 m[SECTOR];
    if (read(ctx, 0, 1, m) != 0) {
        return FAT_E_IO;
    }
    int gpt = scan_gpt(read, ctx, disk, out, cap);
    if (gpt == FAT_E_IO || gpt > 0) {
        return gpt;
    }
    if (m[510] != 0x55 || m[511] != 0xAA) {
        return 0;
    }
    /* A FAT boot sector at LBA 0 (BPB jump + "FAT" type string) is a
     * partitionless volume, not an MBR. */
    if ((m[0] == 0xEB || m[0] == 0xE9) && (tweak_memcmp(m + 54, "FAT", 3) == 0 || tweak_memcmp(m + 82, "FAT", 3) == 0)) {
        if (cap == 0) {
            return 0;
        }
        tweak_memset(&out[0], 0, sizeof(out[0]));
        out[0].lba = 0;
        out[0].sectors = disk;
        out[0].scheme = PART_WHOLE;
        out[0].index = 0;
        return 1;
    }
    u32 n = 0;
    for (u32 i = 0; i < 4 && n < cap; i++) {
        const u8 *e = m + 446 + i * 16;
        u64 lo = rd32(e + 8);
        u64 len = rd32(e + 12);
        if (!fat_type(e[4]) || lo == 0 || len == 0 || (disk && lo + len > disk)) {
            continue;
        }
        tweak_memset(&out[n], 0, sizeof(out[n]));
        out[n].lba = lo;
        out[n].sectors = len;
        out[n].scheme = PART_MBR;
        out[n].index = i + 1;
        out[n].type[0] = e[4];
        n++;
    }
    return (int)n;
}

static void wr32(u8 *p, u32 v) {
    p[0] = (u8)v, p[1] = (u8)(v >> 8), p[2] = (u8)(v >> 16), p[3] = (u8)(v >> 24);
}
static void wr64(u8 *p, u64 v) {
    wr32(p, (u32)v);
    wr32(p + 4, (u32)(v >> 32));
}

#define GROW_ENTRY_BYTES (128u * 128u) /* the usual 128 entries of 128 bytes */
static u8 g_grow_entries[GROW_ENTRY_BYTES];

int part_gpt_grow(FatReadFn read, PartWriteFn write, PartFlushFn flush, void *ctx, u64 disk, u32 index,
                  u64 *sectors) {
    u8 h[SECTOR];
    if (!write || disk < 128 || read(ctx, 1, 1, h) != 0 || tweak_memcmp(h, "EFI PART", 8) != 0) {
        return -1;
    }
    u32 hsize = rd32(h + 12);
    if (hsize < 92 || hsize > SECTOR) {
        return -1;
    }
    u32 want = rd32(h + 16);
    wr32(h + 16, 0);
    if (part_crc32(h, hsize) != want) {
        return -1;
    }
    u64 first_usable = rd64(h + 40), last_usable = rd64(h + 48), entries = rd64(h + 72);
    u32 count = rd32(h + 80), esize = rd32(h + 84);
    u64 bytes = (u64)count * esize;
    u32 esectors = (u32)((bytes + SECTOR - 1) / SECTOR);
    if (count == 0 || esize < 128 || esize > SECTOR || bytes > GROW_ENTRY_BYTES || index == 0 || index > count ||
        entries < 2 || last_usable < first_usable || last_usable >= disk) {
        return -1;
    }
    u64 new_last = disk - 1 - esectors - 1;
    if (new_last <= last_usable) {
        return 0; /* already fills the disk */
    }
    for (u32 i = 0; i < esectors; i++) {
        if (read(ctx, entries + i, 1, g_grow_entries + (u64)i * SECTOR) != 0) {
            return -1;
        }
    }
    if (part_crc32(g_grow_entries, bytes) != rd32(h + 88)) {
        return -1;
    }
    u8 *e = g_grow_entries + (u64)(index - 1) * esize;
    u64 lo = rd64(e + 32), hi = rd64(e + 40);
    if (is_zero(e, 16) || hi < lo) {
        return -1;
    }
    for (u32 i = 0; i < count; i++) { /* it must be the last partition */
        const u8 *o = g_grow_entries + (u64)i * esize;
        if (i != index - 1 && !is_zero(o, 16) && rd64(o + 40) > hi) {
            return 0;
        }
    }
    wr64(e + 40, new_last);
    u32 ecrc = part_crc32(g_grow_entries, bytes);
    /* Backup: entries, then the header at the disk's last sector. */
    u64 bentries = disk - 1 - esectors;
    u8 b[SECTOR];
    tweak_memcpy(b, h, SECTOR);
    wr64(b + 24, disk - 1);    /* my LBA */
    wr64(b + 32, 1);           /* alternate */
    wr64(b + 48, new_last);
    wr64(b + 72, bentries);
    wr32(b + 88, ecrc);
    wr32(b + 16, 0);
    wr32(b + 16, part_crc32(b, hsize));
    for (u32 i = 0; i < esectors; i++) {
        if (write(ctx, bentries + i, 1, g_grow_entries + (u64)i * SECTOR) != 0) {
            return -1;
        }
    }
    if (write(ctx, disk - 1, 1, b) != 0 || (flush && flush(ctx) != 0)) {
        return -1;
    }
    /* Primary. */
    wr64(h + 32, disk - 1);
    wr64(h + 48, new_last);
    wr32(h + 88, ecrc);
    wr32(h + 16, 0);
    wr32(h + 16, part_crc32(h, hsize));
    for (u32 i = 0; i < esectors; i++) {
        if (write(ctx, entries + i, 1, g_grow_entries + (u64)i * SECTOR) != 0) {
            return -1;
        }
    }
    if (write(ctx, 1, 1, h) != 0) {
        return -1;
    }
    /* The protective MBR's 0xEE entry covers the disk (capped at 2 TiB). */
    u8 m[SECTOR];
    if (read(ctx, 0, 1, m) == 0 && m[510] == 0x55 && m[511] == 0xAA && m[0x1BE + 4] == 0xEE) {
        wr32(m + 0x1BE + 12, disk - 1 > 0xFFFFFFFFu ? 0xFFFFFFFFu : (u32)(disk - 1));
        write(ctx, 0, 1, m);
    }
    if (flush && flush(ctx) != 0) {
        return -1;
    }
    *sectors = new_last - lo + 1;
    return 1;
}

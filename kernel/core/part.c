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

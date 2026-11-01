#include "tweak/ventoy.h"

/* VentoyOsParam (512 bytes, packed):
 *   0 guid[16]  16 chksum  17 disk_guid[16]  33 disk_size u64  41 part_id u16
 *   43 part_type u16  45 img_path[384]  429 img_size u64  437 location_addr u64
 *   445 location_len u32  449 reserved u64[4]  481 disk_signature[4]
 *   485 reserved[27]
 * ventoy_image_location: guid[16], image_sector_size u32, disk_sector_size
 *   u32, region_count u32, then regions (16 bytes each). */

static u32 rd32(const u8 *p) {
    return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24);
}

static u64 rd64(const u8 *p) {
    return (u64)rd32(p) | ((u64)rd32(p + 4) << 32);
}

static int guid_ok(const u8 *g) {
    static const u8 want[16] = VTOY_GUID_BYTES;
    for (int i = 0; i < 16; i++) {
        if (g[i] != want[i]) {
            return 0;
        }
    }
    return 1;
}

int vtoy_parse(const u8 *param, u32 param_len, const u8 *location, u32 location_len, TweakVentoy *out,
               const VtoyRegion **regions) {
    if (!param || param_len < VTOY_OS_PARAM_SIZE || !guid_ok(param)) {
        return -1; /* not a Ventoy block */
    }
    u8 sum = 0;
    for (u32 i = 0; i < VTOY_OS_PARAM_SIZE; i++) {
        sum = (u8)(sum + param[i]);
    }
    if (sum != 0) {
        return -2; /* checksum */
    }
    if (!location || location_len < 28 || !guid_ok(location)) {
        return -3; /* no image location (memdisk mode, or an old Ventoy) */
    }
    u32 isz = rd32(location + 16), dsz = rd32(location + 20), count = rd32(location + 24);
    if (dsz != 512 || (isz != 512 && isz != 2048) || count == 0 || count > VTOY_MAX_REGIONS ||
        28 + (u64)count * sizeof(VtoyRegion) > location_len) {
        return -4;
    }
    for (u32 i = 0; i < sizeof(*out); i++) {
        ((u8 *)out)[i] = 0;
    }
    out->present = VTOY_MODE_DISK;
    out->region_count = count;
    out->image_sector_size = isz;
    out->disk_sector_size = dsz;
    for (int i = 0; i < 16; i++) {
        out->disk_guid[i] = param[17 + i];
    }
    out->disk_size = rd64(param + 33);
    out->image_size = rd64(param + 429);
    u32 n = 0;
    for (; n < sizeof(out->image_path) - 1 && param[45 + n]; n++) {
        out->image_path[n] = (char)param[45 + n];
    }
    out->image_path[n] = 0;
    *regions = (const VtoyRegion *)(const void *)(location + 28);
    return 0;
}

u64 vtoy_disk_sector(const TweakVentoy *v, const VtoyRegion *regions, u64 image_byte) {
    u64 isector = image_byte / v->image_sector_size;
    u32 within = (u32)(image_byte % v->image_sector_size);
    for (u32 i = 0; i < v->region_count; i++) {
        const VtoyRegion *r = &regions[i];
        if (isector >= r->image_start_sector && isector < (u64)r->image_start_sector + r->image_sector_count) {
            u64 per = v->image_sector_size / v->disk_sector_size;
            return r->disk_start_sector + (isector - r->image_start_sector) * per + within / v->disk_sector_size;
        }
    }
    return ~0ull;
}

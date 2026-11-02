#include "tweak/amdip.h"

#include "tweak/string.h"

static u16 rd16(const u8 *p) { return (u16)(p[0] | (p[1] << 8)); }
static u32 rd32(const u8 *p) { return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24); }

/* Byte sum, truncated to 16 bits (the tables' checksum). */
static u16 sum16(const u8 *p, u32 n) {
    u32 s = 0;
    for (u32 i = 0; i < n; i++) {
        s += p[i];
    }
    return (u16)s;
}

int amdip_parse(const u8 *bin, u32 len, AmdIpList *out) {
    tweak_memset(out, 0, sizeof(*out));
    if (len < 16 || rd32(bin) != AMDIP_BINARY_SIGNATURE) {
        return AMDIP_ERR_SIGNATURE;
    }
    out->binary_major = rd16(bin + 4);
    out->binary_minor = rd16(bin + 6);
    const u16 checksum = rd16(bin + 8);
    const u32 size = rd16(bin + 10);
    /* The checksum covers the binary after the checksum field. */
    if (size < 12 || size > len) {
        return AMDIP_ERR_BOUNDS;
    }
    if (sum16(bin + 10, size - 10) != checksum) {
        return AMDIP_ERR_CHECKSUM;
    }
    /* Table list: right after the header (version 1), or after a count
     * (version 2). The IP discovery table is entry 0 in both. */
    const u32 list = out->binary_major >= 2 ? 16 : 12;
    if (list + 8 > size) {
        return AMDIP_ERR_BOUNDS;
    }
    const u32 toff = rd16(bin + list), tsum = rd16(bin + list + 2), tsize = rd16(bin + list + 4);
    if (toff == 0 || tsize < 80 || toff + tsize > size) {
        return AMDIP_ERR_BOUNDS;
    }
    const u8 *t = bin + toff;
    if (rd32(t) != AMDIP_TABLE_SIGNATURE) {
        return AMDIP_ERR_TABLE;
    }
    if (sum16(t, tsize) != tsum) {
        return AMDIP_ERR_CHECKSUM;
    }
    out->table_version = rd16(t + 4);
    const u32 dies = rd16(t + 12);
    if (dies == 0 || dies > 16) {
        return AMDIP_ERR_TABLE;
    }
    out->dies = (u16)dies;
    /* Version 4 can use 64-bit register bases (byte 78, bit 0). */
    const u32 addr_bytes = (out->table_version >= 4 && (t[78] & 1)) ? 8 : 4;
    for (u32 d = 0; d < dies; d++) {
        const u32 die_id = rd16(t + 14 + d * 4);
        const u32 die_off = rd16(t + 16 + d * 4); /* from the start of the binary */
        if (die_off + 4 > size) {
            return AMDIP_ERR_BOUNDS;
        }
        const u32 ips = rd16(bin + die_off + 2);
        u32 at = die_off + 4;
        for (u32 i = 0; i < ips; i++) {
            if (at + 8 > size) {
                return AMDIP_ERR_BOUNDS;
            }
            const u8 *e = bin + at;
            const u32 bases = e[3];
            const u32 entry = 8 + bases * addr_bytes;
            if (at + entry > size) {
                return AMDIP_ERR_BOUNDS;
            }
            if (out->count < AMDIP_MAX) {
                AmdIp *ip = &out->ip[out->count++];
                ip->hw_id = rd16(e);
                ip->die = (u8)die_id;
                ip->instance = e[2];
                ip->major = e[4];
                ip->minor = e[5];
                ip->revision = e[6];
                ip->sub_revision = out->table_version >= 3 ? (u8)(e[7] & 0xF) : 0;
                ip->base0 = bases ? rd32(e + 8) : 0;
            }
            at += entry;
        }
    }
    return AMDIP_OK;
}

const char *amdip_name(u16 hw_id) {
    switch (hw_id) {
    case 1: return "SMU";
    case 2: return "MP2";
    case 3: return "THM";
    case 4: return "SMUIO";
    case 5: return "FUSE";
    case 6: return "CLKA";
    case 10: return "PWR";
    case 11: return "GC";
    case 12: return "VCN";
    case 13: return "AZ";
    case 14: return "ACP";
    case 15: return "DCI";
    case 21: return "VPE";
    case 22: return "UMSCH";
    case 24: return "IOHC";
    case 34: return "MMHUB";
    case 35: return "ATHUB";
    case 40: return "OSSSYS";
    case 41: return "HDP";
    case 42: return "SDMA0";
    case 43: return "SDMA1";
    case 44: return "ISP";
    case 46: return "DF";
    case 47: return "CLKB";
    case 68: return "SDMA2";
    case 69: return "SDMA3";
    case 70: return "PCIE";
    case 91: return "LSDMA";
    case 108: return "NBIO";
    case 150: return "UMC";
    case 200: return "XGMI";
    case 255: return "PSP";
    case 271: return "DCN";
    case 272: return "DIO";
    case 294: return "ATU";
    default: return 0;
    }
}

const AmdIp *amdip_find(const AmdIpList *list, u16 hw_id) {
    for (u32 i = 0; i < list->count; i++) {
        if (list->ip[i].hw_id == hw_id) {
            return &list->ip[i];
        }
    }
    return 0;
}

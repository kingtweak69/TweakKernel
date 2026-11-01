#include "tweak/usbstor.h"

#include "tweak/string.h"

#define DT_CONFIG 2
#define DT_INTERFACE 4
#define DT_ENDPOINT 5
#define DT_SS_COMPANION 48

int usb_parse_storage(const u8 *d, u32 len, UsbStorageIface *out) {
    if (len < 9 || d[1] != DT_CONFIG || d[0] < 9) {
        return -1;
    }
    u32 total = (u32)d[2] | ((u32)d[3] << 8);
    if (total < len) {
        len = total;
    }
    UsbStorageIface s;
    tweak_memset(&s, 0, sizeof(s));
    s.config = d[5];
    int in_iface = 0;
    u8 *last_burst = 0; /* the burst field of the endpoint just read */
    for (u32 off = 0; off < len;) {
        if (off + 2 > len) {
            return -1;
        }
        u8 dl = d[off];
        if (dl < 2 || off + dl > len) {
            return -1;
        }
        const u8 *p = d + off;
        if (p[1] == DT_INTERFACE) {
            if (dl < 9) {
                return -1;
            }
            if (in_iface && s.ep_in && s.ep_out) {
                break; /* the previous interface was complete */
            }
            in_iface = p[3] == 0 && p[5] == 8 && p[6] == 6 && p[7] == 0x50;
            s.iface = p[2];
            s.ep_in = s.ep_out = 0;
            last_burst = 0;
        } else if (p[1] == DT_ENDPOINT && in_iface) {
            if (dl < 7) {
                return -1;
            }
            u16 mps = (u16)(((u32)p[4] | ((u32)p[5] << 8)) & 0x7FF);
            last_burst = 0;
            if ((p[3] & 3) == 2 && mps && (p[2] & 0x0F)) {
                if ((p[2] & 0x80) && !s.ep_in) {
                    s.ep_in = p[2];
                    s.mps_in = mps;
                    last_burst = &s.burst_in;
                } else if (!(p[2] & 0x80) && !s.ep_out) {
                    s.ep_out = p[2];
                    s.mps_out = mps;
                    last_burst = &s.burst_out;
                }
            }
        } else if (p[1] == DT_SS_COMPANION && last_burst) {
            if (dl < 6) {
                return -1;
            }
            *last_burst = p[2] > 15 ? 15 : p[2];
            last_burst = 0;
        }
        off += dl;
    }
    if (!in_iface || !s.ep_in || !s.ep_out) {
        return 0;
    }
    *out = s;
    return 1;
}

static void put32(u8 *p, u32 v) {
    p[0] = (u8)v;
    p[1] = (u8)(v >> 8);
    p[2] = (u8)(v >> 16);
    p[3] = (u8)(v >> 24);
}

static u32 get32(const u8 *p) {
    return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24);
}

static u32 be32(const u8 *p) {
    return ((u32)p[0] << 24) | ((u32)p[1] << 16) | ((u32)p[2] << 8) | p[3];
}

void usbstor_cbw(u8 out[31], u32 tag, u32 data_len, int in, u8 lun, const u8 *cdb, u8 cdb_len) {
    tweak_memset(out, 0, 31);
    put32(out, 0x43425355u); /* "USBC" */
    put32(out + 4, tag);
    put32(out + 8, data_len);
    out[12] = in ? 0x80 : 0;
    out[13] = lun & 15;
    out[14] = cdb_len & 31;
    for (u8 i = 0; i < cdb_len && i < 16; i++) {
        out[15 + i] = cdb[i];
    }
}

int usbstor_csw(const u8 *csw, u32 len, u32 tag, u32 *residue) {
    if (len != 13 || get32(csw) != 0x53425355u || get32(csw + 4) != tag || csw[12] > 2) {
        return -1; /* "USBS", the same tag, a known status */
    }
    *residue = get32(csw + 8);
    return csw[12];
}

static u8 cdb_clear(u8 cdb[16]) {
    tweak_memset(cdb, 0, 16);
    return 0;
}

u8 scsi_inquiry(u8 cdb[16], u8 alloc) {
    cdb_clear(cdb);
    cdb[0] = 0x12;
    cdb[4] = alloc;
    return 6;
}

u8 scsi_test_unit_ready(u8 cdb[16]) {
    cdb_clear(cdb);
    return 6;
}

u8 scsi_request_sense(u8 cdb[16], u8 alloc) {
    cdb_clear(cdb);
    cdb[0] = 0x03;
    cdb[4] = alloc;
    return 6;
}

u8 scsi_read_capacity10(u8 cdb[16]) {
    cdb_clear(cdb);
    cdb[0] = 0x25;
    return 10;
}

u8 scsi_read_capacity16(u8 cdb[16]) {
    cdb_clear(cdb);
    cdb[0] = 0x9E; /* SERVICE ACTION IN(16) */
    cdb[1] = 0x10; /* READ CAPACITY(16) */
    cdb[13] = 32;  /* allocation length */
    return 16;
}

u8 scsi_rw(u8 cdb[16], int write, u64 lba, u32 blocks) {
    cdb_clear(cdb);
    if (lba + blocks <= 0xFFFFFFFFull && blocks <= 0xFFFF) {
        cdb[0] = write ? 0x2A : 0x28;
        cdb[2] = (u8)(lba >> 24);
        cdb[3] = (u8)(lba >> 16);
        cdb[4] = (u8)(lba >> 8);
        cdb[5] = (u8)lba;
        cdb[7] = (u8)(blocks >> 8);
        cdb[8] = (u8)blocks;
        return 10;
    }
    cdb[0] = write ? 0x8A : 0x88;
    for (int i = 0; i < 8; i++) {
        cdb[2 + i] = (u8)(lba >> (56 - 8 * i));
    }
    for (int i = 0; i < 4; i++) {
        cdb[10 + i] = (u8)(blocks >> (24 - 8 * i));
    }
    return 16;
}

u8 scsi_sync_cache(u8 cdb[16]) {
    cdb_clear(cdb);
    cdb[0] = 0x35;
    return 10;
}

int scsi_capacity10(const u8 *r, u32 len, u64 *blocks, u32 *block_size) {
    if (len < 8) {
        return -1;
    }
    u32 last = be32(r);
    *block_size = be32(r + 4);
    if (last == 0xFFFFFFFFu) {
        return 1;
    }
    *blocks = (u64)last + 1;
    return *block_size ? 0 : -1;
}

int scsi_capacity16(const u8 *r, u32 len, u64 *blocks, u32 *block_size) {
    if (len < 12) {
        return -1;
    }
    u64 last = ((u64)be32(r) << 32) | be32(r + 4);
    *block_size = be32(r + 8);
    if (last == ~0ull || !*block_size) {
        return -1;
    }
    *blocks = last + 1;
    return 0;
}

int scsi_sense_key(const u8 *r, u32 len) {
    if (len < 3) {
        return -1;
    }
    u8 code = r[0] & 0x7F;
    if (code == 0x70 || code == 0x71) {
        return r[2] & 15; /* fixed format */
    }
    if (code == 0x72 || code == 0x73) {
        return r[1] & 15; /* descriptor format */
    }
    return -1;
}

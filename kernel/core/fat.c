#include "tweak/fat.h"

#include "tweak/string.h"

/* Read-only FAT. See include/tweak/fat.h. */

#define DIR_ENTRY 32u
#define DIR_MAX_ENTRIES 65536u /* the FAT limit: a directory is at most 2 MiB */
#define NO_LBA (~0ULL)

static u16 rd16(const u8 *p) {
    return (u16)(p[0] | (p[1] << 8));
}
static u32 rd32(const u8 *p) {
    return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24);
}

static int pow2(u32 v) {
    return v && (v & (v - 1)) == 0;
}

static int sector(FatVol *v, u64 rel, const u8 **out) {
    if (rel >= v->sectors) {
        return FAT_E_CORRUPT;
    }
    u64 lba = v->base + rel;
    if (v->scratch_lba != lba) {
        v->scratch_lba = NO_LBA;
        if (v->read(v->ctx, lba, 1, v->scratch) != 0) {
            return FAT_E_IO;
        }
        v->scratch_lba = lba;
    }
    *out = v->scratch;
    return FAT_OK;
}

int fat_mount(FatVol *v, FatReadFn read, void *ctx, u64 base, u64 sectors) {
    tweak_memset(v, 0, sizeof(*v));
    v->read = read;
    v->ctx = ctx;
    v->base = base;
    v->sectors = sectors ? sectors : ~0ULL;
    v->scratch_lba = NO_LBA;
    const u8 *b;
    int rc = sector(v, 0, &b);
    if (rc) {
        return rc;
    }
    u32 bps = rd16(b + 11);
    u32 spc = b[13];
    u32 reserved = rd16(b + 14);
    u32 nfats = b[16];
    u32 root_entries = rd16(b + 17);
    u64 total = rd16(b + 19);
    u32 fatsz = rd16(b + 22);
    if (total == 0) {
        total = rd32(b + 32);
    }
    if (fatsz == 0) {
        fatsz = rd32(b + 36);
    }
    if (b[510] != 0x55 || b[511] != 0xAA || bps != FAT_SECTOR || !pow2(spc) || spc > 128 || reserved == 0 ||
        nfats == 0 || nfats > 2 || fatsz == 0 || total == 0) {
        return FAT_E_NOTFAT;
    }
    if (sectors && total > sectors) {
        return FAT_E_CORRUPT;
    }
    v->sectors = total;
    u32 root_sectors = (root_entries * DIR_ENTRY + FAT_SECTOR - 1) / FAT_SECTOR;
    u64 meta = (u64)reserved + (u64)nfats * fatsz + root_sectors;
    if (meta >= total) {
        return FAT_E_CORRUPT;
    }
    u64 clusters = (total - meta) / spc;
    if (clusters == 0 || clusters > 0x0FFFFFF5ULL) {
        return FAT_E_CORRUPT;
    }
    v->type = clusters < 4085 ? 12 : clusters < 65525 ? 16 : 32;
    /* The FAT must have an entry for every cluster (plus the two reserved). */
    u64 need = v->type == 32 ? (clusters + 2) * 4 : v->type == 16 ? (clusters + 2) * 2 : ((clusters + 2) * 3 + 1) / 2;
    if ((u64)fatsz * FAT_SECTOR < need) {
        return FAT_E_CORRUPT;
    }
    v->spc = spc;
    v->clusters = (u32)clusters;
    v->fat_lba = reserved;
    v->root_lba = (u64)reserved + (u64)nfats * fatsz;
    v->root_sectors = root_sectors;
    v->data_lba = meta;
    const u8 *label;
    if (v->type == 32) {
        if (root_entries != 0) {
            return FAT_E_CORRUPT;
        }
        v->root_cluster = rd32(b + 44);
        if (v->root_cluster < 2 || v->root_cluster > v->clusters + 1) {
            return FAT_E_CORRUPT;
        }
        label = b + 71;
    } else {
        if (root_entries == 0) {
            return FAT_E_CORRUPT;
        }
        label = b + 43;
    }
    int n = 11;
    while (n > 0 && (label[n - 1] == ' ' || label[n - 1] == 0)) {
        n--;
    }
    for (int i = 0; i < n; i++) {
        v->label[i] = (label[i] >= 0x20 && label[i] < 0x7F) ? (char)label[i] : '?';
    }
    v->label[n] = 0;
    return FAT_OK;
}

/* ------------------------------------------------------------ the FAT */

static int fat_byte(FatVol *v, u64 off, u8 *out) {
    const u8 *s;
    int rc = sector(v, v->fat_lba + off / FAT_SECTOR, &s);
    if (rc) {
        return rc;
    }
    *out = s[off % FAT_SECTOR];
    return FAT_OK;
}

/* Follows one link. *next is 0 at end of chain. */
static int fat_next(FatVol *v, u32 c, u32 *next) {
    if (c < 2 || c > v->clusters + 1) {
        return FAT_E_CORRUPT;
    }
    u32 val = 0;
    u32 width = v->type == 32 ? 4 : v->type == 16 ? 2 : 0;
    if (width) {
        for (u32 i = 0; i < width; i++) {
            u8 b;
            int rc = fat_byte(v, (u64)c * width + i, &b);
            if (rc) {
                return rc;
            }
            val |= (u32)b << (8 * i);
        }
    } else {
        u8 lo, hi;
        u64 off = (u64)c + c / 2;
        int rc = fat_byte(v, off, &lo);
        if (rc == 0) {
            rc = fat_byte(v, off + 1, &hi);
        }
        if (rc) {
            return rc;
        }
        val = (u32)lo | ((u32)hi << 8);
        val = (c & 1) ? val >> 4 : val & 0xFFF;
    }
    u32 eoc = v->type == 32 ? 0x0FFFFFF8u : v->type == 16 ? 0xFFF8u : 0xFF8u;
    if (v->type == 32) {
        val &= 0x0FFFFFFFu;
    }
    if (val >= eoc) {
        *next = 0;
        return FAT_OK;
    }
    if (val < 2 || val > v->clusters + 1) {
        return FAT_E_CORRUPT; /* free, reserved or bad cluster inside a chain */
    }
    *next = val;
    return FAT_OK;
}

static u64 cluster_bytes(const FatVol *v) {
    return (u64)v->spc * FAT_SECTOR;
}

/* Finds the cluster holding chain index idx, using and updating the cursor.
 * *c is 0 when the chain ends first. */
static int seek_cluster(FatVol *v, FatNode *n, u64 idx, u32 *c) {
    u32 cur = n->first_cluster;
    u64 at = 0;
    if (n->cur_cluster && n->cur_index <= idx) {
        cur = n->cur_cluster;
        at = n->cur_index;
    }
    while (cur && at < idx) {
        if (idx - at > v->clusters) {
            return FAT_E_CORRUPT; /* longer than the volume: a loop */
        }
        int rc = fat_next(v, cur, &cur);
        if (rc) {
            return rc;
        }
        at++;
    }
    if (cur) {
        n->cur_cluster = cur;
        n->cur_index = at;
    }
    *c = cur;
    return FAT_OK;
}

/* Raw read through a node's cluster chain (or the fixed root), ignoring the
 * directory-entry size. Returns bytes read; stops at end of chain. */
static i64 chain_read(FatVol *v, FatNode *n, u64 off, u8 *buf, u64 len) {
    u64 done = 0;
    while (done < len) {
        u64 pos = off + done;
        u64 lba;
        u64 avail; /* sectors readable contiguously from lba */
        if (n->fixed_root) {
            u64 s = pos / FAT_SECTOR;
            if (s >= v->root_sectors) {
                break;
            }
            lba = v->root_lba + s;
            avail = v->root_sectors - s;
        } else {
            u64 cb = cluster_bytes(v);
            u32 c = 0;
            int rc = seek_cluster(v, n, pos / cb, &c);
            if (rc) {
                return rc;
            }
            if (c == 0) {
                break;
            }
            u64 in = (pos % cb) / FAT_SECTOR;
            lba = v->data_lba + (u64)(c - 2) * v->spc + in;
            avail = v->spc - in;
        }
        u64 in_sec = pos % FAT_SECTOR;
        u64 want = len - done;
        if (in_sec == 0 && want >= FAT_SECTOR) {
            u64 cnt = want / FAT_SECTOR;
            if (cnt > avail) {
                cnt = avail;
            }
            if (cnt > 128) {
                cnt = 128;
            }
            if (lba + cnt > v->sectors) {
                return FAT_E_CORRUPT;
            }
            if (v->read(v->ctx, v->base + lba, (u32)cnt, buf + done) != 0) {
                return FAT_E_IO;
            }
            done += cnt * FAT_SECTOR;
        } else {
            const u8 *s;
            int rc = sector(v, lba, &s);
            if (rc) {
                return rc;
            }
            u64 n2 = FAT_SECTOR - in_sec < want ? FAT_SECTOR - in_sec : want;
            tweak_memcpy(buf + done, s + in_sec, n2);
            done += n2;
        }
    }
    return (i64)done;
}

i64 fat_read(FatVol *v, FatNode *n, u64 off, void *buf, u64 len) {
    if (n->is_dir) {
        return FAT_E_PATH;
    }
    if (off >= n->size || len == 0) {
        return 0;
    }
    if (len > n->size - off) {
        len = n->size - off;
    }
    if (n->first_cluster == 0) {
        return FAT_E_CORRUPT; /* nonzero size but no data */
    }
    i64 got = chain_read(v, n, off, buf, len);
    if (got >= 0 && (u64)got != len) {
        return FAT_E_CORRUPT; /* the chain is shorter than the recorded size */
    }
    return got;
}

/* ------------------------------------------------------------ directories */

static void root_node(const FatVol *v, FatNode *n) {
    tweak_memset(n, 0, sizeof(*n));
    n->is_dir = 1;
    n->attr = FAT_ATTR_DIR;
    if (v->type == 32) {
        n->first_cluster = v->root_cluster;
    } else {
        n->fixed_root = 1;
    }
}

static u8 lfn_sum(const u8 *name11) {
    u8 s = 0;
    for (int i = 0; i < 11; i++) {
        s = (u8)(((s & 1) << 7) + (s >> 1) + name11[i]);
    }
    return s;
}

static u16 fold(u16 c) {
    return (c >= 'a' && c <= 'z') ? (u16)(c - 32) : c;
}

/* Decodes UTF-8 into UCS-2 (BMP). Returns the unit count, or -1. */
static int utf8_to_ucs2(const char *s, u64 len, u16 *out, u32 cap) {
    u32 n = 0;
    for (u64 i = 0; i < len;) {
        u8 c = (u8)s[i];
        u32 cp;
        u32 extra;
        if (c < 0x80) {
            cp = c;
            extra = 0;
        } else if ((c & 0xE0) == 0xC0) {
            cp = c & 0x1F;
            extra = 1;
        } else if ((c & 0xF0) == 0xE0) {
            cp = c & 0x0F;
            extra = 2;
        } else {
            return -1; /* outside the BMP: FAT LFN would need surrogates */
        }
        if (extra && i + extra >= len) {
            return -1;
        }
        for (u32 k = 1; k <= extra; k++) {
            u8 cc = (u8)s[i + k];
            if ((cc & 0xC0) != 0x80) {
                return -1;
            }
            cp = (cp << 6) | (cc & 0x3F);
        }
        if ((extra == 1 && cp < 0x80) || (extra == 2 && (cp < 0x800 || (cp >= 0xD800 && cp <= 0xDFFF)))) {
            return -1;
        }
        if (n >= cap) {
            return -1;
        }
        out[n++] = (u16)cp;
        i += extra + 1;
    }
    return (int)n;
}

static u32 ucs2_to_utf8(const u16 *in, u32 n, char *out, u32 cap) {
    u32 o = 0;
    for (u32 i = 0; i < n; i++) {
        u16 c = in[i];
        u32 need = c < 0x80 ? 1 : c < 0x800 ? 2 : 3;
        if (o + need + 1 > cap) {
            break;
        }
        if (need == 1) {
            out[o++] = (char)c;
        } else if (need == 2) {
            out[o++] = (char)(0xC0 | (c >> 6));
            out[o++] = (char)(0x80 | (c & 0x3F));
        } else {
            out[o++] = (char)(0xE0 | (c >> 12));
            out[o++] = (char)(0x80 | ((c >> 6) & 0x3F));
            out[o++] = (char)(0x80 | (c & 0x3F));
        }
    }
    if (cap) {
        out[o < cap ? o : cap - 1] = 0;
    }
    return o;
}

/* 8.3 directory name to "BASE.EXT" (NT lowercase flags applied). */
static u32 short_name(const u8 *e, u16 *out) {
    u32 n = 0;
    int lower_base = (e[12] & 0x08) != 0;
    int lower_ext = (e[12] & 0x10) != 0;
    int bl = 8;
    while (bl > 0 && e[bl - 1] == ' ') {
        bl--;
    }
    for (int i = 0; i < bl; i++) {
        u16 c = (i == 0 && e[0] == 0x05) ? 0xE5 : e[i];
        out[n++] = (lower_base && c >= 'A' && c <= 'Z') ? (u16)(c + 32) : c;
    }
    int el = 3;
    while (el > 0 && e[8 + el - 1] == ' ') {
        el--;
    }
    if (el) {
        out[n++] = '.';
        for (int i = 0; i < el; i++) {
            u16 c = e[8 + i];
            out[n++] = (lower_ext && c >= 'A' && c <= 'Z') ? (u16)(c + 32) : c;
        }
    }
    return n;
}

typedef struct {
    u16 lfn[20 * 13]; /* 20 LFN entries of 13 units; names are capped at 255 */
    u32 lfn_len;
    u8 lfn_sum;
    int lfn_next; /* expected next sequence number, 0 when none pending */
    u16 sname[13];
    u32 sname_len;
} DirName;

static void node_from(const u8 *e, u32 fat_type, FatNode *n) {
    tweak_memset(n, 0, sizeof(*n));
    n->attr = e[11];
    n->first_cluster = rd16(e + 26) | (fat_type == 32 ? (u32)rd16(e + 20) << 16 : 0);
    n->is_dir = (e[11] & FAT_ATTR_DIR) != 0;
    n->size = n->is_dir ? 0 : rd32(e + 28);
}

/* Calls back for each live entry; stops when cb returns nonzero (that value
 * is returned) or at the end (0). */
typedef int (*DirFn)(void *ctx, const u8 *e, const DirName *dn);

static int walk_dir(FatVol *v, const FatNode *dir, DirFn cb, void *ctx) {
    FatNode d = *dir;
    d.cur_cluster = 0;
    d.cur_index = 0;
    DirName dn;
    dn.lfn_next = 0;
    dn.lfn_len = 0;
    u8 e[DIR_ENTRY];
    for (u32 i = 0; i < DIR_MAX_ENTRIES; i++) {
        i64 got = chain_read(v, &d, (u64)i * DIR_ENTRY, e, DIR_ENTRY);
        if (got < 0) {
            return (int)got;
        }
        if (got != DIR_ENTRY || e[0] == 0x00) {
            return 0;
        }
        if (e[0] == 0xE5) {
            dn.lfn_next = 0;
            dn.lfn_len = 0;
            continue;
        }
        if ((e[11] & 0x3F) == FAT_ATTR_LFN) {
            int seq = e[0] & 0x1F;
            if (e[0] & 0x40) {
                if (seq == 0 || seq > 20) {
                    dn.lfn_next = 0;
                    dn.lfn_len = 0;
                    continue;
                }
                dn.lfn_len = (u32)seq * 13;
                dn.lfn_sum = e[13];
                for (u32 k = 0; k < dn.lfn_len; k++) {
                    dn.lfn[k] = 0xFFFF;
                }
            } else if (dn.lfn_len == 0 || seq != dn.lfn_next || e[13] != dn.lfn_sum) {
                dn.lfn_next = 0;
                dn.lfn_len = 0;
                continue;
            }
            static const u8 at[13] = {1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30};
            for (u32 k = 0; k < 13; k++) {
                dn.lfn[(seq - 1) * 13 + k] = rd16(e + at[k]);
            }
            dn.lfn_next = seq - 1;
            continue;
        }
        int have_lfn = dn.lfn_next == 0 && dn.lfn_len && dn.lfn_sum == lfn_sum(e);
        if (!have_lfn) {
            dn.lfn_len = 0;
        } else {
            u32 n = 0;
            while (n < dn.lfn_len && dn.lfn[n] != 0 && dn.lfn[n] != 0xFFFF) {
                n++;
            }
            dn.lfn_len = n > FAT_NAME_MAX ? FAT_NAME_MAX : n;
        }
        dn.lfn_next = 0;
        if (e[11] & FAT_ATTR_LABEL) {
            dn.lfn_len = 0;
            continue;
        }
        dn.sname_len = short_name(e, dn.sname);
        int rc = cb(ctx, e, &dn);
        dn.lfn_len = 0;
        if (rc) {
            return rc;
        }
    }
    return FAT_E_CORRUPT;
}

typedef struct {
    const u16 *want;
    u32 len;
    u32 fat_type;
    FatNode *out;
} Find;

static int eq(const u16 *a, u32 an, const u16 *b, u32 bn) {
    if (an != bn) {
        return 0;
    }
    for (u32 i = 0; i < an; i++) {
        if (fold(a[i]) != fold(b[i])) {
            return 0;
        }
    }
    return 1;
}

static int find_cb(void *ctx, const u8 *e, const DirName *dn) {
    Find *f = ctx;
    if ((dn->lfn_len && eq(dn->lfn, dn->lfn_len, f->want, f->len)) || eq(dn->sname, dn->sname_len, f->want, f->len)) {
        node_from(e, f->fat_type, f->out);
        return 1;
    }
    return 0;
}

int fat_lookup(FatVol *v, const char *path, u64 len, FatNode *out) {
    if (len > FAT_PATH_MAX) {
        return FAT_E_PATH;
    }
    FatNode cur;
    root_node(v, &cur);
    u64 i = 0;
    while (i < len) {
        while (i < len && (path[i] == '\\' || path[i] == '/')) {
            i++;
        }
        u64 start = i;
        while (i < len && path[i] != '\\' && path[i] != '/') {
            if (path[i] == 0) {
                return FAT_E_PATH;
            }
            i++;
        }
        if (i == start) {
            break;
        }
        if (!cur.is_dir) {
            return FAT_E_PATH;
        }
        u16 want[FAT_NAME_MAX];
        int n = utf8_to_ucs2(path + start, i - start, want, FAT_NAME_MAX);
        if (n <= 0) {
            return FAT_E_PATH;
        }
        if (n == 1 && want[0] == '.') {
            continue;
        }
        FatNode next;
        Find f = {want, (u32)n, v->type, &next};
        int rc = walk_dir(v, &cur, find_cb, &f);
        if (rc < 0) {
            return rc;
        }
        if (rc == 0) {
            return FAT_E_NOENT;
        }
        if (next.is_dir && next.first_cluster == 0) {
            root_node(v, &next); /* ".." pointing at the root */
        }
        if (next.first_cluster && (next.first_cluster < 2 || next.first_cluster > v->clusters + 1)) {
            return FAT_E_CORRUPT;
        }
        cur = next;
    }
    *out = cur;
    return FAT_OK;
}

typedef struct {
    u32 want;
    u32 seen;
    u32 fat_type;
    FatNode *out;
    char *name;
    u32 cap;
} Nth;

static int nth_cb(void *ctx, const u8 *e, const DirName *dn) {
    Nth *t = ctx;
    if (t->seen++ != t->want) {
        return 0;
    }
    node_from(e, t->fat_type, t->out);
    if (t->name) {
        if (dn->lfn_len) {
            ucs2_to_utf8(dn->lfn, dn->lfn_len, t->name, t->cap);
        } else {
            ucs2_to_utf8(dn->sname, dn->sname_len, t->name, t->cap);
        }
    }
    return 1;
}

int fat_readdir(FatVol *v, const FatNode *dir, u32 index, FatNode *out, char *name, u32 cap) {
    if (!dir->is_dir) {
        return FAT_E_PATH;
    }
    Nth t = {index, 0, v->type, out, name, cap};
    return walk_dir(v, dir, nth_cb, &t);
}

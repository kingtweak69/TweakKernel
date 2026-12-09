#include "tweak/tfs.h"

#include "tweak/heap.h"
#include "tweak/string.h"

/* TweakFS v1. See include/tweak/tfs.h for the format and the guarantees.
 *
 * Transaction model. Every block allocated during a transaction has a
 * private buffer in the dirty table and may be modified freely; it is not
 * referenced by the committed tree. Modifying a committed block means
 * copying it into a newly allocated block (copy-on-write) and releasing the
 * old one into `frees`, which only becomes reusable after the commit. The
 * bitmap is brought up to date at commit time (its own copy-on-write may
 * allocate and release blocks, so that runs to a fixed point), then all
 * dirty blocks are written, flushed, and the alternate superblock is
 * written and flushed. Any failure before the superblock leaves the disk
 * exactly as committed; an I/O failure makes the volume read-only. */

#define BLK TFS_BLOCK
#define BITS_PER_BLOCK (TFS_BLOCK * 8ULL)

typedef struct {
    u32 ino;
    u16 rec_len;
    u8 name_len;
    u8 type;
} DirEnt;
#define DIRENT_HDR 8u

static u64 ptrs_at(int level) {
    u64 n = 1;
    for (int i = 0; i < level; i++) {
        n *= TFS_PTRS;
    }
    return n;
}

/* ------------------------------------------------------------- sets */

static u32 hslot(u64 v, u32 cap) {
    return (u32)((v * 0x9E3779B97F4A7C15ULL) >> 32) & (cap - 1);
}

static void hash_put(u64 *h, u32 cap, u64 v) {
    u32 i = hslot(v, cap);
    while (h[i]) {
        i = (i + 1) & (cap - 1);
    }
    h[i] = v;
}

/* Block numbers are >= 2, so 0 marks an empty hash slot. */
static int list_push(TfsList *l, u64 v) {
    if (l->n == l->cap) {
        u32 cap = l->cap ? l->cap * 2 : 64;
        u64 *nv = kmalloc((u64)cap * sizeof(u64));
        if (!nv) {
            return -1;
        }
        if (l->v) {
            tweak_memcpy(nv, l->v, (u64)l->n * sizeof(u64));
            kfree(l->v);
        }
        l->v = nv;
        l->cap = cap;
    }
    if ((l->n + 1) * 2 > l->hcap) {
        u32 hcap = l->hcap ? l->hcap * 2 : 128;
        u64 *nh = kmalloc((u64)hcap * sizeof(u64));
        if (!nh) {
            return -1;
        }
        tweak_memset(nh, 0, (u64)hcap * sizeof(u64));
        for (u32 i = 0; i < l->n; i++) {
            hash_put(nh, hcap, l->v[i]);
        }
        kfree(l->hash);
        l->hash = nh;
        l->hcap = hcap;
    }
    hash_put(l->hash, l->hcap, v);
    l->v[l->n++] = v;
    return 0;
}

static int list_has(const TfsList *l, u64 v) {
    if (!l->hcap) {
        return 0;
    }
    for (u32 i = hslot(v, l->hcap); l->hash[i]; i = (i + 1) & (l->hcap - 1)) {
        if (l->hash[i] == v) {
            return 1;
        }
    }
    return 0;
}

static void list_clear(TfsList *l) {
    kfree(l->v);
    kfree(l->hash);
    l->v = 0;
    l->hash = 0;
    l->n = l->cap = l->hcap = 0;
}

/* ---------------------------------------------------------- blocks */

#define TFS_READ_RUN 64u /* blocks per device request on file reads */
#define TFS_BC_WAYS 4u

/* Where the read cache's blocks live. The defaults use the kernel heap
 * (8 MiB of cache); the kernel (tfs_cache.c) gives it free physical pages,
 * up to 512 MiB, so programs read again (the Claude app's 100 MiB bundle)
 * come from memory instead of a slow VPS disk. */
__attribute__((weak)) u32 tfs_cache_blocks(void) {
    return 2048;
}
__attribute__((weak)) void *tfs_cache_page_alloc(void) {
    return kmalloc(TFS_BLOCK);
}
__attribute__((weak)) void tfs_cache_page_free(void *p) {
    kfree(p);
}

static int dev_read_raw(TfsVol *v, u64 blk, void *buf) {
    return v->dev.read(v->dev.ctx, v->base + blk * TFS_SECTORS_PER_BLOCK, TFS_SECTORS_PER_BLOCK, buf) ? TFS_E_IO : 0;
}

static void bc_init(TfsVol *v) {
    v->bc_sets = tfs_cache_blocks() / TFS_BC_WAYS;
    if (v->bc_sets == 0) {
        v->bc_sets = 1;
    }
    const u32 n = v->bc_sets * TFS_BC_WAYS;
    v->bc_blk = kmalloc(n * sizeof(u64));
    v->bc_data = kmalloc(n * sizeof(u8 *));
    v->bc_used = kmalloc(n * sizeof(u32));
    if (!v->bc_blk || !v->bc_data || !v->bc_used) {
        kfree(v->bc_blk);
        kfree(v->bc_data);
        kfree(v->bc_used);
        v->bc_blk = 0;
        v->bc_data = 0;
        v->bc_used = 0;
        return;
    }
    for (u32 i = 0; i < n; i++) {
        v->bc_blk[i] = ~0ULL;
        v->bc_data[i] = 0;
        v->bc_used[i] = 0;
    }
    v->bc_clock = 0;
}

static void bc_free(TfsVol *v) {
    if (v->bc_data) {
        for (u32 i = 0; i < v->bc_sets * TFS_BC_WAYS; i++) {
            if (v->bc_data[i]) {
                tfs_cache_page_free(v->bc_data[i]);
            }
        }
    }
    kfree(v->bc_blk);
    kfree(v->bc_data);
    kfree(v->bc_used);
    v->bc_blk = 0;
    v->bc_data = 0;
    v->bc_used = 0;
}

/* The way holding blk, or -1. */
static int bc_find(TfsVol *v, u64 blk) {
    u32 set = (u32)(blk % v->bc_sets) * TFS_BC_WAYS;
    for (u32 w = 0; w < TFS_BC_WAYS; w++) {
        if (v->bc_blk[set + w] == blk) {
            return (int)(set + w);
        }
    }
    return -1;
}

/* Records blk's device contents (after a read or a write). */
static void bc_put(TfsVol *v, u64 blk, const void *data) {
    if (!v->bc_blk) {
        return;
    }
    int at = bc_find(v, blk);
    if (at < 0) {
        u32 set = (u32)(blk % v->bc_sets) * TFS_BC_WAYS;
        u32 pick = set;
        for (u32 w = 1; w < TFS_BC_WAYS; w++) {
            if (v->bc_used[set + w] < v->bc_used[pick]) {
                pick = set + w;
            }
        }
        if (!v->bc_data[pick]) {
            v->bc_data[pick] = tfs_cache_page_alloc();
            if (!v->bc_data[pick]) {
                return;
            }
        }
        at = (int)pick;
    }
    v->bc_blk[at] = ~0ULL;
    tweak_memcpy(v->bc_data[at], data, BLK);
    v->bc_blk[at] = blk;
    v->bc_used[at] = ++v->bc_clock;
}

static int dev_read(TfsVol *v, u64 blk, void *buf) {
    if (v->bc_blk) {
        int at = bc_find(v, blk);
        if (at >= 0) {
            tweak_memcpy(buf, v->bc_data[at], BLK);
            v->bc_used[at] = ++v->bc_clock;
            return 0;
        }
    }
    int rc = dev_read_raw(v, blk, buf);
    if (rc == 0) {
        bc_put(v, blk, buf);
    }
    return rc;
}

/* 0.21 batching: an undo entry for the operation in progress. A failed
 * push marks the operation as not undoable (undo_on 2): if it then fails,
 * the whole transaction goes, as without batching. */
static void undo_push(TfsVol *v, TfsBuf *b, u8 *copy) {
    if (v->nundo == v->capundo) {
        u32 cap = v->capundo ? v->capundo * 2 : 32;
        TfsUndo *nu = kmalloc((u64)cap * sizeof(TfsUndo));
        if (!nu) {
            v->undo_on = 2;
            kfree(copy);
            return;
        }
        if (v->undo) {
            tweak_memcpy(nu, v->undo, (u64)v->nundo * sizeof(TfsUndo));
            kfree(v->undo);
        }
        v->undo = nu;
        v->capundo = cap;
    }
    v->undo[v->nundo].b = b;
    v->undo[v->nundo].copy = copy;
    v->nundo++;
}

static TfsBuf *dirty_find(TfsVol *v, u64 blk) {
    for (TfsBuf *b = v->dirty[blk % TFS_HASH]; b; b = b->next) {
        if (b->blk == blk) {
            return b;
        }
    }
    return 0;
}

static TfsBuf *dirty_add(TfsVol *v, u64 blk) {
    TfsBuf *b = kmalloc(sizeof(TfsBuf));
    u8 *d = kmalloc(BLK);
    if (!b || !d) {
        kfree(b);
        kfree(d);
        return 0;
    }
    tweak_memset(d, 0, BLK);
    b->blk = blk;
    b->data = d;
    b->op = v->op;
    b->saved = 0;
    b->next = v->dirty[blk % TFS_HASH];
    v->dirty[blk % TFS_HASH] = b;
    v->ndirty++;
    return b;
}

static void dirty_drop(TfsVol *v, u64 blk) {
    TfsBuf **pp = &v->dirty[blk % TFS_HASH];
    while (*pp) {
        TfsBuf *b = *pp;
        if (b->blk == blk) {
            *pp = b->next;
            v->ndirty--;
            if (v->undo_on == 1 && b->op != v->op) {
                undo_push(v, b, 0); /* an earlier operation's block: kept for undo */
                if (v->undo_on == 1) {
                    return;
                }
            }
            kfree(b->data);
            kfree(b);
            return;
        }
        pp = &b->next;
    }
}

/* Contents of a block as the transaction sees it. */
static int get_block(TfsVol *v, u64 blk, const u8 **out) {
    if (blk < 2 || blk >= v->blocks) {
        return TFS_E_CORRUPT;
    }
    TfsBuf *d = dirty_find(v, blk);
    if (d) {
        *out = d->data;
        return 0;
    }
    for (u32 i = 0; i < 4; i++) {
        if (v->cache_data[i] && v->cache_blk[i] == blk) {
            *out = v->cache_data[i];
            return 0;
        }
    }
    u32 slot = v->cache_next++ % 4;
    if (!v->cache_data[slot]) {
        v->cache_data[slot] = kmalloc(BLK);
        if (!v->cache_data[slot]) {
            return TFS_E_NOMEM;
        }
    }
    v->cache_blk[slot] = ~0ULL;
    int rc = dev_read(v, blk, v->cache_data[slot]);
    if (rc) {
        return rc;
    }
    v->cache_blk[slot] = blk;
    *out = v->cache_data[slot];
    return 0;
}

/* --------------------------------------------------------- bitmap */

static int bitmap_get(TfsVol *v, u64 blk, int *set);
static int file_map(TfsVol *v, const TfsInode *ino, u64 fb, u64 *blk);

static int bitmap_get(TfsVol *v, u64 blk, int *set) {
    u64 bb = 0;
    int rc = file_map(v, &v->sb.bmap, blk / BITS_PER_BLOCK, &bb);
    if (rc) {
        return rc;
    }
    if (!bb) {
        *set = 0; /* a hole: never written, all free (see tfs_grow) */
        return 0;
    }
    const u8 *d;
    rc = get_block(v, bb, &d);
    if (rc) {
        return rc;
    }
    u64 bit = blk % BITS_PER_BLOCK;
    *set = (d[bit / 8] >> (bit % 8)) & 1;
    return 0;
}

static int alloc_block(TfsVol *v, u64 *out) {
    u64 start = v->alloc_hint >= 2 && v->alloc_hint < v->blocks ? v->alloc_hint : 2;
    for (u64 k = 0; k < v->blocks - 2; k++) {
        u64 b = 2 + (start - 2 + k) % (v->blocks - 2);
        /* Skip whole bitmap bytes that are full. */
        if (b % 8 == 0 && b + 8 <= v->blocks) {
            u64 bb = 0;
            const u8 *d;
            if (file_map(v, &v->sb.bmap, b / BITS_PER_BLOCK, &bb) == 0 && bb && get_block(v, bb, &d) == 0 &&
                d[(b % BITS_PER_BLOCK) / 8] == 0xFF) {
                k += 7;
                continue;
            }
        }
        int set = 0;
        int rc = bitmap_get(v, b, &set);
        if (rc) {
            return rc;
        }
        if (set || dirty_find(v, b) || list_has(&v->frees, b)) {
            continue;
        }
        if (!dirty_add(v, b)) {
            return TFS_E_NOMEM;
        }
        v->alloc_hint = b + 1;
        *out = b;
        return 0;
    }
    return TFS_E_NOSPC;
}

/* Gives back a block: a transaction's own block is simply dropped; a
 * committed one is freed at commit. */
static int release_block(TfsVol *v, u64 blk) {
    if (dirty_find(v, blk)) {
        dirty_drop(v, blk);
        return 0;
    }
    if (list_has(&v->frees, blk)) {
        return TFS_E_CORRUPT; /* released twice: a shared block */
    }
    return list_push(&v->frees, blk) ? TFS_E_NOMEM : 0;
}

/* Makes *slot point at a block owned by this transaction and returns its
 * buffer: allocates a zeroed block for a hole, copies a committed block. */
static int cow(TfsVol *v, u64 *slot, u8 **buf) {
    u64 old = *slot;
    if (old) {
        TfsBuf *d = dirty_find(v, old);
        if (d) {
            if (v->undo_on == 1 && d->op != v->op && d->saved != v->op) {
                u8 *copy = kmalloc(BLK);
                if (copy) {
                    tweak_memcpy(copy, d->data, BLK);
                    undo_push(v, d, copy);
                } else {
                    v->undo_on = 2;
                }
                d->saved = v->op;
            }
            *buf = d->data;
            return 0;
        }
    }
    const u8 *src = 0;
    if (old) {
        int rc = get_block(v, old, &src);
        if (rc) {
            return rc;
        }
    }
    u64 nb = 0;
    int rc = alloc_block(v, &nb);
    if (rc) {
        return rc;
    }
    TfsBuf *d = dirty_find(v, nb);
    if (old) {
        /* get_block may have returned a cache slot; it is still valid here
         * because alloc_block reads the bitmap through the cache, so re-read. */
        rc = get_block(v, old, &src);
        if (rc) {
            return rc;
        }
        tweak_memcpy(d->data, src, BLK);
        rc = release_block(v, old);
        if (rc) {
            return rc;
        }
    }
    *slot = nb;
    *buf = d->data;
    return 0;
}

/* --------------------------------------------------------- file maps */

/* Splits file block fb into a pointer path: *top is the inode slot, idx[]
 * the indexes within each pointer block (depth entries). */
static int path_of(const TfsInode *ino, u64 fb, const u64 **top, u32 *depth, u32 idx[3]) {
    if (fb < TFS_DIRECT) {
        *top = &ino->direct[fb];
        *depth = 0;
        return 0;
    }
    fb -= TFS_DIRECT;
    for (int level = 1; level <= 3; level++) {
        u64 span = ptrs_at(level);
        if (fb < span) {
            *top = level == 1 ? &ino->ind : level == 2 ? &ino->dind : &ino->tind;
            *depth = (u32)level;
            for (int k = level - 1; k >= 0; k--) {
                idx[level - 1 - k] = (u32)((fb / ptrs_at(k)) % TFS_PTRS);
            }
            return 0;
        }
        fb -= span;
    }
    return TFS_E_CORRUPT; /* beyond the triple-indirect range */
}

static u64 rd64(const u8 *p) {
    u64 v;
    tweak_memcpy(&v, p, 8);
    return v;
}

static int file_map(TfsVol *v, const TfsInode *ino, u64 fb, u64 *blk) {
    const u64 *top;
    u32 depth, idx[3];
    int rc = path_of(ino, fb, &top, &depth, idx);
    if (rc) {
        return rc;
    }
    u64 b = *top;
    for (u32 i = 0; i < depth && b; i++) {
        const u8 *d;
        rc = get_block(v, b, &d);
        if (rc) {
            return rc;
        }
        b = rd64(d + (u64)idx[i] * 8);
    }
    if (b && (b < 2 || b >= v->blocks)) {
        return TFS_E_CORRUPT;
    }
    *blk = b;
    return 0;
}

/* Writable buffer for file block fb, copying every pointer on the way. */
static int file_map_write(TfsVol *v, TfsInode *ino, u64 fb, u8 **out) {
    const u64 *ctop;
    u32 depth, idx[3];
    int rc = path_of(ino, fb, &ctop, &depth, idx);
    if (rc) {
        return rc;
    }
    u64 *slot = (u64 *)(uptr)ctop;
    u8 *buf = 0;
    for (u32 i = 0; i <= depth; i++) {
        rc = cow(v, slot, &buf);
        if (rc) {
            return rc;
        }
        if (i < depth) {
            slot = (u64 *)(void *)(buf + (u64)idx[i] * 8);
        }
    }
    *out = buf;
    return 0;
}

/* Releases every block of the subtree under *slot whose file blocks lie at
 * or beyond `keep` (relative to `first`), clearing the slots that become
 * empty. level 0 is a data block. */
static int trim(TfsVol *v, u64 *slot, int level, u64 first, u64 keep) {
    if (!*slot) {
        return 0;
    }
    u64 span = ptrs_at(level);
    if (first >= keep) {
        /* Entirely beyond: release the whole subtree. */
        if (level > 0) {
            const u8 *d;
            int rc = get_block(v, *slot, &d);
            if (rc) {
                return rc;
            }
            /* Heap, not stack: kernel stacks are 16 KiB and this recurses. */
            u64 *kids = kmalloc(BLK);
            if (!kids) {
                return TFS_E_NOMEM;
            }
            tweak_memcpy(kids, d, BLK);
            for (u32 i = 0; i < TFS_PTRS && rc == 0; i++) {
                if (kids[i]) {
                    rc = trim(v, &kids[i], level - 1, first + i * ptrs_at(level - 1), keep);
                }
            }
            kfree(kids);
            if (rc) {
                return rc;
            }
        }
        int rc = release_block(v, *slot);
        *slot = 0;
        return rc;
    }
    if (level == 0 || first + span <= keep) {
        return 0; /* entirely kept */
    }
    u8 *buf;
    int rc = cow(v, slot, &buf);
    if (rc) {
        return rc;
    }
    for (u32 i = 0; i < TFS_PTRS; i++) {
        u64 *child = (u64 *)(void *)(buf + (u64)i * 8);
        rc = trim(v, child, level - 1, first + i * ptrs_at(level - 1), keep);
        if (rc) {
            return rc;
        }
    }
    return 0;
}

/* Frees file blocks at index >= keep and zeroes the tail of the last kept
 * block, so a later extension reads zeros. */
static int shrink(TfsVol *v, TfsInode *ino, u64 new_size) {
    u64 keep = (new_size + BLK - 1) / BLK;
    for (u64 i = keep; i < TFS_DIRECT; i++) {
        int rc = trim(v, &ino->direct[i], 0, i, keep);
        if (rc) {
            return rc;
        }
    }
    u64 first = TFS_DIRECT;
    u64 *tops[3] = {&ino->ind, &ino->dind, &ino->tind};
    for (int level = 1; level <= 3; level++) {
        int rc = trim(v, tops[level - 1], level, first, keep);
        if (rc) {
            return rc;
        }
        first += ptrs_at(level);
    }
    if (new_size % BLK) {
        u64 b = 0;
        int rc = file_map(v, ino, new_size / BLK, &b);
        if (rc) {
            return rc;
        }
        if (b) {
            u8 *buf;
            rc = file_map_write(v, ino, new_size / BLK, &buf);
            if (rc) {
                return rc;
            }
            tweak_memset(buf + new_size % BLK, 0, BLK - new_size % BLK);
        }
    }
    return 0;
}

/* ---------------------------------------------------------- inodes */

static u64 inode_count(const TfsVol *v) {
    return v->sb.itab.size / TFS_INODE_BYTES;
}

/* Inode `ino` of the tree rooted at `itab` (the live table or a snapshot's). */
static int inode_get_in(TfsVol *v, const TfsInode *itab, u32 ino, TfsInode *out) {
    if (ino == 0 || ino >= itab->size / TFS_INODE_BYTES) {
        return TFS_E_CORRUPT;
    }
    u64 b = 0;
    int rc = file_map(v, itab, ino / TFS_INODES_PER_BLOCK, &b);
    if (rc) {
        return rc;
    }
    if (!b) {
        return TFS_E_CORRUPT;
    }
    const u8 *d;
    rc = get_block(v, b, &d);
    if (rc) {
        return rc;
    }
    tweak_memcpy(out, d + (ino % TFS_INODES_PER_BLOCK) * TFS_INODE_BYTES, TFS_INODE_BYTES);
    return 0;
}

static int inode_get(TfsVol *v, u32 ino, TfsInode *out) {
    return inode_get_in(v, &v->sb.itab, ino, out);
}

static int inode_mut(TfsVol *v, u32 ino, TfsInode **out) {
    if (ino == 0 || ino >= inode_count(v)) {
        return TFS_E_CORRUPT;
    }
    u8 *buf;
    int rc = file_map_write(v, &v->sb.itab, ino / TFS_INODES_PER_BLOCK, &buf);
    if (rc) {
        return rc;
    }
    *out = (TfsInode *)(void *)(buf + (ino % TFS_INODES_PER_BLOCK) * TFS_INODE_BYTES);
    return 0;
}

static u64 now(TfsVol *v) {
    return v->dev.now ? v->dev.now() : 0;
}

static int inode_alloc(TfsVol *v, u32 type, u32 *out) {
    u64 n = inode_count(v);
    u64 start = v->sb.inode_hint > 0 && v->sb.inode_hint < n ? v->sb.inode_hint : 1;
    for (u64 k = 0; k < n; k++) {
        u32 ino = (u32)(1 + (start - 1 + k) % (n - 1 ? n - 1 : 1));
        if (ino >= n) {
            continue;
        }
        TfsInode cur;
        int rc = inode_get(v, ino, &cur);
        if (rc) {
            return rc;
        }
        if (cur.type == TFS_FREE) {
            *out = ino;
            goto init;
        }
    }
    /* Grow the inode table by one block. */
    if (n + TFS_INODES_PER_BLOCK > TFS_MAX_INODES) {
        return TFS_E_NOSPC;
    }
    {
        u8 *buf;
        int rc = file_map_write(v, &v->sb.itab, n / TFS_INODES_PER_BLOCK, &buf);
        if (rc) {
            return rc;
        }
        v->sb.itab.size += BLK;
        *out = (u32)(n ? n : 1);
    }
init : {
    TfsInode *p;
    int rc = inode_mut(v, *out, &p);
    if (rc) {
        return rc;
    }
    tweak_memset(p, 0, sizeof(*p));
    p->type = (u16)type;
    p->links = 1;
    p->mtime = p->ctime = now(v);
    p->generation = v->sb.generation + 1;
    v->sb.inode_hint = *out + 1;
    return 0;
}
}

/* ------------------------------------------------------- directories */

static u8 fold(u8 c) {
    return c >= 'a' && c <= 'z' ? (u8)(c - 32) : c;
}

static int name_eq(const u8 *a, u32 al, const char *b, u32 bl) {
    if (al != bl) {
        return 0;
    }
    for (u32 i = 0; i < al; i++) {
        if (fold(a[i]) != fold((u8)b[i])) {
            return 0;
        }
    }
    return 1;
}

static int name_ok(const char *n, u64 len) {
    if (len == 0 || len > TFS_NAME_MAX || (len == 1 && n[0] == '.') || (len == 2 && n[0] == '.' && n[1] == '.')) {
        return 0;
    }
    for (u64 i = 0; i < len; i++) {
        u8 c = (u8)n[i];
        if (c < 0x20 || c == 0x7F || c == '/' || c == '\\') {
            return 0;
        }
    }
    return 1;
}

/* Validates one directory block's entry chain. */
static int ent_ok(const u8 *d, u32 off, DirEnt *e) {
    if (off + DIRENT_HDR > BLK) {
        return 0;
    }
    tweak_memcpy(e, d + off, sizeof(*e));
    return e->rec_len >= DIRENT_HDR && (e->rec_len & 7) == 0 && off + e->rec_len <= BLK &&
           (u32)e->name_len + DIRENT_HDR <= e->rec_len && (e->ino == 0 || e->name_len > 0);
}

typedef int (*EntFn)(void *ctx, u64 blkidx, u32 off, const DirEnt *e, const u8 *name);

/* Calls fn for every entry (live or free); stops on a nonzero return. */
/* Walks the entries from block first_bi on (0: the whole directory). */
static int dir_walk_from(TfsVol *v, const TfsInode *dir, u64 first_bi, EntFn fn, void *ctx) {
    if (dir->type != TFS_DIR || dir->size % BLK) {
        return TFS_E_CORRUPT;
    }
    for (u64 bi = first_bi; bi < dir->size / BLK; bi++) {
        u64 b = 0;
        int rc = file_map(v, dir, bi, &b);
        if (rc) {
            return rc;
        }
        if (!b) {
            return TFS_E_CORRUPT;
        }
        const u8 *d;
        rc = get_block(v, b, &d);
        if (rc) {
            return rc;
        }
        /* A private copy: callbacks read other blocks through the cache,
         * and may recurse (rename's cycle check), so not on the stack. */
        u8 *copy = kmalloc(BLK);
        if (!copy) {
            return TFS_E_NOMEM;
        }
        tweak_memcpy(copy, d, BLK);
        for (u32 off = 0; off < BLK && rc == 0;) {
            DirEnt e;
            if (!ent_ok(copy, off, &e)) {
                rc = TFS_E_CORRUPT;
                break;
            }
            rc = fn(ctx, bi, off, &e, copy + off + DIRENT_HDR);
            off += e.rec_len;
        }
        kfree(copy);
        if (rc) {
            return rc;
        }
    }
    return 0;
}

static int dir_walk(TfsVol *v, const TfsInode *dir, EntFn fn, void *ctx) {
    return dir_walk_from(v, dir, 0, fn, ctx);
}

typedef struct {
    const char *name;
    u32 len;
    u32 ino;
    u64 blkidx;
    u32 off;
} FindCtx;

static int find_fn(void *ctx, u64 bi, u32 off, const DirEnt *e, const u8 *name) {
    FindCtx *f = ctx;
    if (e->ino && name_eq(name, e->name_len, f->name, f->len)) {
        f->ino = e->ino;
        f->blkidx = bi;
        f->off = off;
        return 1;
    }
    return 0;
}

static int dir_find(TfsVol *v, u32 dir_ino, const char *name, u32 len, FindCtx *out) {
    TfsInode dir;
    int rc = inode_get(v, dir_ino, &dir);
    if (rc) {
        return rc;
    }
    if (dir.type != TFS_DIR) {
        return TFS_E_NOTDIR;
    }
    out->name = name;
    out->len = len;
    out->ino = 0;
    rc = dir_walk(v, &dir, find_fn, out);
    return rc < 0 ? rc : rc == 1 ? 0 : TFS_E_NOENT;
}

typedef struct {
    u32 need;
    int found;
    u64 blkidx;
    u32 off;
    int split; /* insert after a live entry's name */
} SpaceCtx;

static u32 ent_size(u32 name_len) {
    return (DIRENT_HDR + name_len + 7) & ~7u;
}

static int space_fn(void *ctx, u64 bi, u32 off, const DirEnt *e, const u8 *name) {
    (void)name;
    SpaceCtx *s = ctx;
    if (e->ino == 0 && e->rec_len >= s->need) {
        s->found = 1, s->blkidx = bi, s->off = off, s->split = 0;
        return 1;
    }
    if (e->ino && e->rec_len - ent_size(e->name_len) >= s->need) {
        s->found = 1, s->blkidx = bi, s->off = off, s->split = 1;
        return 1;
    }
    return 0;
}

static int dir_add(TfsVol *v, u32 dir_ino, const char *name, u32 len, u32 ino, u32 type) {
    TfsInode cur;
    int rc = inode_get(v, dir_ino, &cur);
    if (rc) {
        return rc;
    }
    SpaceCtx s = {ent_size(len), 0, 0, 0, 0};
    rc = dir_walk(v, &cur, space_fn, &s);
    if (rc < 0) {
        return rc;
    }
    TfsInode *dir;
    rc = inode_mut(v, dir_ino, &dir);
    if (rc) {
        return rc;
    }
    u8 *buf;
    if (!s.found) {
        s.blkidx = dir->size / BLK;
        s.off = 0;
        rc = file_map_write(v, dir, s.blkidx, &buf);
        if (rc) {
            return rc;
        }
        tweak_memset(buf, 0, BLK);
        DirEnt e = {0, BLK, 0, 0};
        tweak_memcpy(buf, &e, sizeof(e));
        dir->size += BLK;
    } else {
        rc = file_map_write(v, dir, s.blkidx, &buf);
        if (rc) {
            return rc;
        }
        if (s.split) {
            DirEnt live;
            tweak_memcpy(&live, buf + s.off, sizeof(live));
            u32 keep = ent_size(live.name_len);
            u32 rest = live.rec_len - keep;
            live.rec_len = (u16)keep;
            tweak_memcpy(buf + s.off, &live, sizeof(live));
            s.off += keep;
            DirEnt e = {0, (u16)rest, 0, 0};
            tweak_memcpy(buf + s.off, &e, sizeof(e));
        }
    }
    DirEnt slot;
    tweak_memcpy(&slot, buf + s.off, sizeof(slot));
    slot.ino = ino;
    slot.name_len = (u8)len;
    slot.type = (u8)type;
    tweak_memcpy(buf + s.off, &slot, sizeof(slot));
    tweak_memcpy(buf + s.off + DIRENT_HDR, name, len);
    dir->mtime = now(v);
    return 0;
}

static int dir_del(TfsVol *v, u32 dir_ino, const FindCtx *f) {
    TfsInode *dir;
    int rc = inode_mut(v, dir_ino, &dir);
    if (rc) {
        return rc;
    }
    u8 *buf;
    rc = file_map_write(v, dir, f->blkidx, &buf);
    if (rc) {
        return rc;
    }
    DirEnt e;
    tweak_memcpy(&e, buf + f->off, sizeof(e));
    e.ino = 0;
    tweak_memcpy(buf + f->off, &e, sizeof(e));
    dir->mtime = now(v);
    return 0;
}

static int any_fn(void *ctx, u64 bi, u32 off, const DirEnt *e, const u8 *name) {
    (void)ctx, (void)bi, (void)off, (void)name;
    return e->ino != 0;
}

/* ------------------------------------------------------------- paths */

/* Walks all but the last component. name and nlen receive the last one (none for
 * the root). */
static int walk_parent(TfsVol *v, const char *path, u64 len, u32 *parent, const char **name, u32 *nlen) {
    if (len > TFS_PATH_MAX) {
        return TFS_E_PATH;
    }
    u32 cur = TFS_ROOT_INO;
    const char *last = 0;
    u32 last_len = 0;
    u64 i = 0;
    for (;;) {
        while (i < len && (path[i] == '/' || path[i] == '\\')) {
            i++;
        }
        if (i >= len) {
            break;
        }
        u64 s = i;
        while (i < len && path[i] != '/' && path[i] != '\\') {
            if (path[i] == 0) {
                return TFS_E_PATH;
            }
            i++;
        }
        if (i - s == 1 && path[s] == '.') {
            continue;
        }
        if (last) {
            FindCtx f;
            int rc = dir_find(v, cur, last, last_len, &f);
            if (rc) {
                return rc;
            }
            cur = f.ino;
        }
        if (!name_ok(path + s, i - s)) {
            return TFS_E_PATH;
        }
        last = path + s;
        last_len = (u32)(i - s);
    }
    *parent = cur;
    *name = last;
    *nlen = last_len;
    return 0;
}

static void fill_stat(u32 ino, const TfsInode *n, TfsStat *out) {
    out->ino = ino;
    out->type = n->type;
    out->size = n->type == TFS_FILE ? n->size : 0;
    out->mtime = n->mtime;
}

int tfs_lookup(TfsVol *v, const char *path, u64 len, TfsStat *out) {
    u32 parent;
    const char *name;
    u32 nlen;
    int rc = walk_parent(v, path, len, &parent, &name, &nlen);
    if (rc) {
        return rc;
    }
    u32 ino = parent;
    if (name) {
        FindCtx f;
        rc = dir_find(v, parent, name, nlen, &f);
        if (rc) {
            return rc;
        }
        ino = f.ino;
    }
    TfsInode n;
    rc = inode_get(v, ino, &n);
    if (rc) {
        return rc;
    }
    if (n.type != TFS_FILE && n.type != TFS_DIR) {
        return TFS_E_CORRUPT; /* an entry naming a free inode */
    }
    fill_stat(ino, &n, out);
    return 0;
}

int tfs_stat(TfsVol *v, u32 ino, TfsStat *out) {
    TfsInode n;
    int rc = inode_get(v, ino, &n);
    if (rc) {
        return rc;
    }
    if (n.type != TFS_FILE && n.type != TFS_DIR) {
        return TFS_E_NOENT;
    }
    fill_stat(ino, &n, out);
    return 0;
}

i64 tfs_read(TfsVol *v, u32 ino, u64 off, void *buf, u64 len) {
    TfsInode n;
    int rc = inode_get(v, ino, &n);
    if (rc) {
        return rc;
    }
    if (n.type == TFS_DIR) {
        return TFS_E_ISDIR;
    }
    if (n.type != TFS_FILE) {
        return TFS_E_NOENT;
    }
    if (off >= n.size || len == 0) {
        return 0;
    }
    if (len > n.size - off) {
        len = n.size - off;
    }
    u8 *out = buf;
    u64 done = 0;
    while (done < len) {
        u64 pos = off + done;
        u64 in = pos % BLK;
        u64 chunk = BLK - in < len - done ? BLK - in : len - done;
        u64 b = 0;
        rc = file_map(v, &n, pos / BLK, &b);
        if (rc) {
            return rc;
        }
        if (!b) {
            tweak_memset(out + done, 0, chunk);
        } else if (chunk == BLK && !dirty_find(v, b) && v->bc_blk && bc_find(v, b) >= 0) {
            /* A whole block already in the read cache. */
            int at = bc_find(v, b);
            tweak_memcpy(out + done, v->bc_data[at], BLK);
            v->bc_used[at] = ++v->bc_clock;
        } else if (chunk == BLK && !dirty_find(v, b)) {
            /* Whole file blocks, past both caches: a run of them that lies
             * contiguous on the device is one request (0.20.2: was one per
             * block, ~20000 requests to load an 80 MB program). */
            u64 run = 1;
            while (run < TFS_READ_RUN && done + (run + 1) * BLK <= len) {
                u64 nb = 0;
                if (file_map(v, &n, pos / BLK + run, &nb) || nb != b + run || dirty_find(v, nb) ||
                    (v->bc_blk && bc_find(v, nb) >= 0)) {
                    break;
                }
                run++;
            }
            rc = v->dev.read(v->dev.ctx, v->base + b * TFS_SECTORS_PER_BLOCK, (u32)(run * TFS_SECTORS_PER_BLOCK),
                             out + done)
                     ? TFS_E_IO
                     : 0;
            if (rc) {
                return rc;
            }
            for (u64 k = 0; k < run; k++) {
                bc_put(v, b + k, out + done + k * BLK); /* read again from memory */
            }
            done += run * BLK;
            continue;
        } else {
            const u8 *d;
            rc = get_block(v, b, &d);
            if (rc) {
                return rc;
            }
            tweak_memcpy(out + done, d + in, chunk);
        }
        done += chunk;
    }
    return (i64)done;
}

typedef struct {
    u32 want;
    u32 seen;
    u32 ino;
    char *name;
    u32 cap;
} NthCtx;

static int nth_fn(void *ctx, u64 bi, u32 off, const DirEnt *e, const u8 *name) {
    (void)bi, (void)off;
    NthCtx *t = ctx;
    if (!e->ino || t->seen++ != t->want) {
        return 0;
    }
    t->ino = e->ino;
    if (t->name && t->cap) {
        u32 n = e->name_len < t->cap - 1 ? e->name_len : t->cap - 1;
        tweak_memcpy(t->name, name, n);
        t->name[n] = 0;
    }
    return 1;
}

int tfs_readdir(TfsVol *v, u32 dir_ino, u32 index, TfsStat *out, char *name, u32 cap) {
    TfsInode dir;
    int rc = inode_get(v, dir_ino, &dir);
    if (rc) {
        return rc;
    }
    if (dir.type != TFS_DIR) {
        return TFS_E_NOTDIR;
    }
    NthCtx t = {index, 0, 0, name, cap};
    rc = dir_walk(v, &dir, nth_fn, &t);
    if (rc <= 0) {
        return rc;
    }
    return tfs_stat(v, t.ino, out) == 0 ? 1 : TFS_E_CORRUPT;
}

typedef struct {
    u64 from; /* first slot position to consider */
    u32 ino;
    u64 pos;
    char *name;
    u32 cap;
} CookieCtx;

static int cookie_fn(void *ctx, u64 bi, u32 off, const DirEnt *e, const u8 *name) {
    CookieCtx *t = ctx;
    u64 pos = bi * BLK + off;
    if (!e->ino || pos < t->from) {
        return 0;
    }
    t->ino = e->ino;
    t->pos = pos;
    if (t->name && t->cap) {
        u32 n = e->name_len < t->cap - 1 ? e->name_len : t->cap - 1;
        tweak_memcpy(t->name, name, n);
        t->name[n] = 0;
    }
    return 1;
}

int tfs_readdir_cookie(TfsVol *v, u32 dir_ino, u32 cookie, TfsStat *out, char *name, u32 cap, u32 *next) {
    TfsInode dir;
    int rc = inode_get(v, dir_ino, &dir);
    if (rc) {
        return rc;
    }
    if (dir.type != TFS_DIR) {
        return TFS_E_NOTDIR;
    }
    CookieCtx t = {cookie, 0, 0, name, cap};
    /* Start at the cookie's block: a listing reads each block once instead
     * of the whole directory per entry. */
    rc = dir_walk_from(v, &dir, cookie / BLK, cookie_fn, &t);
    if (rc <= 0) {
        return rc;
    }
    if (t.pos + 1 > 0xFFFFFFFFull) {
        return TFS_E_CORRUPT; /* a directory beyond 4 GiB: not made by this driver */
    }
    *next = (u32)(t.pos + 1);
    return tfs_stat(v, t.ino, out) == 0 ? 1 : TFS_E_CORRUPT;
}

/* ------------------------------------------------------- transactions */

static void cache_forget(TfsVol *v, u64 blk) {
    for (u32 i = 0; i < 4; i++) {
        if (v->cache_blk[i] == blk) {
            v->cache_blk[i] = ~0ULL;
        }
    }
}

/* The operation succeeded: its undo entries are not needed. */
static void undo_forget(TfsVol *v) {
    for (u32 i = 0; i < v->nundo; i++) {
        if (v->undo[i].copy) {
            kfree(v->undo[i].copy);
        } else {
            kfree(v->undo[i].b->data); /* dropped for good */
            kfree(v->undo[i].b);
        }
    }
    v->nundo = 0;
    v->undo_on = 0;
}

static void txn_clear(TfsVol *v) {
    for (u32 h = 0; h < TFS_HASH; h++) {
        TfsBuf *b = v->dirty[h];
        while (b) {
            TfsBuf *n = b->next;
            kfree(b->data);
            kfree(b);
            b = n;
        }
        v->dirty[h] = 0;
    }
    v->ndirty = 0;
    v->grown = 0;
    list_clear(&v->frees);
    v->in_txn = 0;
    v->pending = 0;
    undo_forget(v);
}

static int begin(TfsVol *v) {
    if (!v->writable) {
        return TFS_E_ROFS;
    }
    v->op++;
    if (v->in_txn && v->pending) {
        /* Earlier operations are pending: this one must be undoable alone. */
        v->undo_on = 1;
        v->nundo = 0;
        v->op_sb = v->sb;
        v->op_frees = v->frees.n;
        v->op_grown = v->grown;
        v->op_hint = v->alloc_hint;
    }
    v->in_txn = 1;
    return 0;
}

static int abort_txn(TfsVol *v, int rc) {
    txn_clear(v);
    v->sb = v->committed;
    return rc;
}

/* Undoes the operation in progress, keeping the pending ones before it. */
static int abort_op(TfsVol *v, int rc) {
    if (v->undo_on != 1) {
        return abort_txn(v, rc);
    }
    for (u32 i = v->nundo; i-- > 0;) {
        TfsBuf *b = v->undo[i].b;
        if (v->undo[i].copy) {
            tweak_memcpy(b->data, v->undo[i].copy, BLK);
            kfree(v->undo[i].copy);
        } else {
            b->next = v->dirty[b->blk % TFS_HASH];
            v->dirty[b->blk % TFS_HASH] = b;
            v->ndirty++;
        }
    }
    v->nundo = 0;
    v->undo_on = 0;
    /* The blocks this operation added go. */
    for (u32 h = 0; h < TFS_HASH; h++) {
        TfsBuf **pp = &v->dirty[h];
        while (*pp) {
            TfsBuf *b = *pp;
            if (b->op == v->op) {
                *pp = b->next;
                kfree(b->data);
                kfree(b);
                v->ndirty--;
            } else {
                pp = &b->next;
            }
        }
    }
    v->sb = v->op_sb;
    v->grown = v->op_grown;
    v->alloc_hint = v->op_hint;
    if (v->frees.n > v->op_frees) {
        v->frees.n = v->op_frees;
        tweak_memset(v->frees.hash, 0, (u64)v->frees.hcap * sizeof(u64));
        for (u32 i = 0; i < v->frees.n; i++) {
            hash_put(v->frees.hash, v->frees.hcap, v->frees.v[i]);
        }
    }
    return rc;
}

static int bitmap_set(TfsVol *v, u64 blk, int on) {
    u8 *buf;
    int rc = file_map_write(v, &v->sb.bmap, blk / BITS_PER_BLOCK, &buf);
    if (rc) {
        return rc;
    }
    u64 bit = blk % BITS_PER_BLOCK;
    if (on) {
        buf[bit / 8] |= (u8)(1u << (bit % 8));
    } else {
        buf[bit / 8] &= (u8)~(1u << (bit % 8));
    }
    return 0;
}

/* Is blk reachable from a snapshot? (The working `held`, which only
 * changes in snapshot transactions.) */
static int held_get(TfsVol *v, u64 blk, int *set) {
    *set = 0;
    if (v->sb.held.type != TFS_FILE || blk / 8 >= v->sb.held.size) {
        return 0;
    }
    u64 hb = 0;
    int rc = file_map(v, &v->sb.held, blk / BITS_PER_BLOCK, &hb);
    if (rc || !hb) {
        return rc;
    }
    const u8 *d;
    rc = get_block(v, hb, &d);
    if (rc) {
        return rc;
    }
    u64 bit = blk % BITS_PER_BLOCK;
    *set = (d[bit / 8] >> (bit % 8)) & 1;
    return 0;
}

static int commit(TfsVol *v) {
    /* Bring the bitmap up to date. Its copy-on-write allocates and releases
     * blocks too, so repeat until a pass changes nothing. A released block
     * that a snapshot still holds stays allocated. */
    u64 freed = 0;
    for (int pass = 0; pass < 16; pass++) {
        u32 nd = v->ndirty;
        u32 nf = v->frees.n;
        for (u32 h = 0; h < TFS_HASH; h++) {
            for (TfsBuf *b = v->dirty[h]; b; b = b->next) {
                int rc = bitmap_set(v, b->blk, 1);
                if (rc) {
                    return abort_txn(v, rc);
                }
            }
        }
        freed = 0;
        for (u32 i = 0; i < v->frees.n; i++) {
            int held = 0;
            int rc = held_get(v, v->frees.v[i], &held);
            if (rc == 0 && !held) {
                rc = bitmap_set(v, v->frees.v[i], 0);
                freed++;
            }
            if (rc) {
                return abort_txn(v, rc);
            }
        }
        if (v->ndirty == nd && v->frees.n == nf) {
            goto settled;
        }
    }
    return abort_txn(v, TFS_E_CORRUPT);
settled:
    v->sb.generation = v->committed.generation + 1;
    v->sb.free_blocks = v->committed.free_blocks - v->ndirty + freed + v->grown;
    for (u32 h = 0; h < TFS_HASH; h++) {
        for (TfsBuf *b = v->dirty[h]; b; b = b->next) {
            cache_forget(v, b->blk);
            if (v->dev.write(v->dev.ctx, v->base + b->blk * TFS_SECTORS_PER_BLOCK, TFS_SECTORS_PER_BLOCK, b->data)) {
                v->writable = 0;
                return abort_txn(v, TFS_E_IO);
            }
            if (v->bc_blk && bc_find(v, b->blk) >= 0) {
                bc_put(v, b->blk, b->data); /* only blocks already cached: data is not */
            }
        }
    }
    if (v->dev.flush && v->dev.flush(v->dev.ctx)) {
        v->writable = 0;
        return abort_txn(v, TFS_E_IO);
    }
    v->sb.crc = 0;
    v->sb.crc = tfs_crc32(&v->sb, TFS_BLOCK - 4);
    u64 slot = v->sb.generation % 2;
    if (v->bc_blk) {
        int at = bc_find(v, slot);
        if (at >= 0) {
            v->bc_blk[at] = ~0ULL; /* the superblock is re-read from the device */
        }
    }
    if (v->dev.write(v->dev.ctx, v->base + slot * TFS_SECTORS_PER_BLOCK, TFS_SECTORS_PER_BLOCK, &v->sb) ||
        (v->dev.flush && v->dev.flush(v->dev.ctx))) {
        /* The new superblock may or may not be on disk; either way the
         * next mount finds a consistent state. Stop writing. */
        v->writable = 0;
        return abort_txn(v, TFS_E_IO);
    }
    v->committed = v->sb;
    v->commits++;
    txn_clear(v);
    return 0;
}

static int finish(TfsVol *v, int rc) {
    if (rc) {
        return abort_op(v, rc);
    }
    undo_forget(v);
    if (v->batch_max && v->ndirty < v->batch_max) {
        v->pending = 1; /* tfs_sync commits it */
        return 0;
    }
    return commit(v);
}

/* Snapshot operations: committed at once, never left pending. */
static int finish_now(TfsVol *v, int rc) {
    return rc ? abort_txn(v, rc) : commit(v);
}

void tfs_batch(TfsVol *v, u32 max_dirty) {
    tfs_sync(v);
    v->batch_max = max_dirty;
}

int tfs_sync(TfsVol *v) {
    if (!v->in_txn || !v->pending) {
        return 0;
    }
    undo_forget(v);
    return commit(v);
}

/* Grows the volume to fill `sectors` (its partition, after the partition
 * table was grown). One transaction: the bitmap (and the held map) get
 * longer, the new part as a hole, which reads as free; the total and the
 * free count go up. Nothing is written for the new space, so growing to
 * hundreds of GiB is instant. */
int tfs_grow(TfsVol *v, u64 sectors, u64 *old_blocks) {
    {
        int src = tfs_sync(v); /* batched writes first: these work on committed state */
        if (src) {
            return src;
        }
    }
    u64 nb = sectors / TFS_SECTORS_PER_BLOCK;
    u64 ob = v->sb.blocks;
    *old_blocks = ob;
    if (nb <= ob) {
        return 0;
    }
    /* Pointers per file: (12 + 512 + 512^2 + 512^3) blocks of bits. */
    if (nb / BITS_PER_BLOCK >= 12 + 512 + 512ull * 512 + 512ull * 512 * 512) {
        nb = (12 + 512 + 512ull * 512) * (u64)BITS_PER_BLOCK;
    }
    int rc = begin(v);
    if (rc) {
        return rc;
    }
    /* Bits past the old end in the bitmap's last block must be clear. */
    u64 pad_end = (ob + BITS_PER_BLOCK - 1) / BITS_PER_BLOCK * BITS_PER_BLOCK;
    if (pad_end > nb) {
        pad_end = nb;
    }
    for (u64 b = ob; !rc && b < pad_end && b / 8 < v->sb.bmap.size; b++) {
        int set = 0;
        rc = bitmap_get(v, b, &set);
        if (!rc && set) {
            rc = bitmap_set(v, b, 0);
        }
    }
    if (rc) {
        return abort_txn(v, rc);
    }
    u64 bytes = (nb + 7) / 8;
    if (bytes > v->sb.bmap.size) {
        v->sb.bmap.size = bytes;
    }
    if (v->sb.held.type == TFS_FILE) {
        v->sb.held.size = v->sb.bmap.size;
    }
    v->sb.blocks = nb;
    v->blocks = nb;
    v->grown = nb - ob;
    rc = commit(v);
    if (rc) {
        v->blocks = ob;
    }
    return rc;
}

/* ----------------------------------------------------------- mutations */

int tfs_create(TfsVol *v, const char *path, u64 len, u32 type, int exclusive, TfsStat *out) {
    if (type != TFS_FILE && type != TFS_DIR) {
        return TFS_E_PATH;
    }
    u32 parent;
    const char *name;
    u32 nlen;
    int rc = walk_parent(v, path, len, &parent, &name, &nlen);
    if (rc) {
        return rc;
    }
    if (!name) {
        return TFS_E_EXIST; /* the root */
    }
    FindCtx f;
    rc = dir_find(v, parent, name, nlen, &f);
    if (rc == 0) {
        TfsInode n;
        rc = inode_get(v, f.ino, &n);
        if (rc) {
            return rc;
        }
        if (exclusive || n.type != type) {
            return n.type == TFS_DIR && type == TFS_FILE ? TFS_E_ISDIR : TFS_E_EXIST;
        }
        fill_stat(f.ino, &n, out);
        return 0;
    }
    if (rc != TFS_E_NOENT) {
        return rc;
    }
    rc = begin(v);
    if (rc) {
        return rc;
    }
    u32 ino = 0;
    rc = inode_alloc(v, type, &ino);
    if (rc == 0) {
        rc = dir_add(v, parent, name, nlen, ino, type);
    }
    rc = finish(v, rc);
    return rc ? rc : tfs_stat(v, ino, out);
}

i64 tfs_write(TfsVol *v, u32 ino, u64 off, const void *buf, u64 len) {
    if (len == 0) {
        return 0;
    }
    if (off + len < off) {
        return TFS_E_PATH;
    }
    int rc = begin(v);
    if (rc) {
        return rc;
    }
    TfsInode *n;
    rc = inode_mut(v, ino, &n);
    if (rc == 0 && n->type != TFS_FILE) {
        rc = n->type == TFS_DIR ? TFS_E_ISDIR : TFS_E_NOENT;
    }
    const u8 *src = buf;
    for (u64 done = 0; rc == 0 && done < len;) {
        u64 pos = off + done;
        u64 in = pos % BLK;
        u64 chunk = BLK - in < len - done ? BLK - in : len - done;
        u8 *d;
        rc = file_map_write(v, n, pos / BLK, &d);
        if (rc == 0) {
            tweak_memcpy(d + in, src + done, chunk);
            done += chunk;
        }
    }
    if (rc == 0) {
        if (off + len > n->size) {
            n->size = off + len;
        }
        n->mtime = now(v);
        n->generation = v->committed.generation + 1;
    }
    rc = finish(v, rc);
    return rc ? rc : (i64)len;
}

int tfs_truncate(TfsVol *v, u32 ino, u64 size) {
    int rc = begin(v);
    if (rc) {
        return rc;
    }
    TfsInode *n;
    rc = inode_mut(v, ino, &n);
    if (rc == 0 && n->type != TFS_FILE) {
        rc = n->type == TFS_DIR ? TFS_E_ISDIR : TFS_E_NOENT;
    }
    if (rc == 0 && size < n->size) {
        rc = shrink(v, n, size);
    }
    if (rc == 0) {
        n->size = size;
        n->mtime = now(v);
    }
    return finish(v, rc);
}

/* Frees an inode and everything it owns (the caller removed its entry). */
static int inode_free(TfsVol *v, u32 ino) {
    TfsInode *n;
    int rc = inode_mut(v, ino, &n);
    if (rc) {
        return rc;
    }
    rc = shrink(v, n, 0);
    if (rc) {
        return rc;
    }
    tweak_memset(n, 0, sizeof(*n));
    if (ino < v->sb.inode_hint) {
        v->sb.inode_hint = ino;
    }
    return 0;
}

int tfs_remove(TfsVol *v, const char *path, u64 len, TfsBusyFn busy, void *bctx) {
    u32 parent;
    const char *name;
    u32 nlen;
    int rc = walk_parent(v, path, len, &parent, &name, &nlen);
    if (rc) {
        return rc;
    }
    if (!name) {
        return TFS_E_BUSY; /* the root */
    }
    FindCtx f;
    rc = dir_find(v, parent, name, nlen, &f);
    if (rc) {
        return rc;
    }
    TfsInode n;
    rc = inode_get(v, f.ino, &n);
    if (rc) {
        return rc;
    }
    if (n.type == TFS_DIR) {
        rc = dir_walk(v, &n, any_fn, 0);
        if (rc < 0) {
            return rc;
        }
        if (rc == 1) {
            return TFS_E_NOTEMPTY;
        }
    }
    if (busy && busy(bctx, f.ino)) {
        return TFS_E_BUSY;
    }
    rc = begin(v);
    if (rc) {
        return rc;
    }
    rc = dir_del(v, parent, &f);
    if (rc == 0) {
        rc = inode_free(v, f.ino);
    }
    return finish(v, rc);
}

/* Is `anc` an ancestor of (or equal to) `ino`? Walks down from anc. */
static int contains(TfsVol *v, u32 anc, u32 ino, int depth);

typedef struct {
    TfsVol *v;
    u32 target;
    int depth;
    int hit;
} ContainCtx;

static int contain_fn(void *ctx, u64 bi, u32 off, const DirEnt *e, const u8 *name) {
    (void)bi, (void)off, (void)name;
    ContainCtx *c = ctx;
    if (e->ino && e->type == TFS_DIR) {
        int r = contains(c->v, e->ino, c->target, c->depth + 1);
        if (r < 0) {
            return r;
        }
        if (r) {
            c->hit = 1;
            return 1;
        }
    }
    return 0;
}

static int contains(TfsVol *v, u32 anc, u32 ino, int depth) {
    if (anc == ino) {
        return 1;
    }
    if (depth > 64) {
        return TFS_E_CORRUPT;
    }
    TfsInode n;
    int rc = inode_get(v, anc, &n);
    if (rc) {
        return rc;
    }
    if (n.type != TFS_DIR) {
        return 0;
    }
    ContainCtx c = {v, ino, depth, 0};
    rc = dir_walk(v, &n, contain_fn, &c);
    return rc < 0 ? rc : c.hit;
}

int tfs_rename(TfsVol *v, const char *from, u64 flen, const char *to, u64 tlen, TfsBusyFn busy, void *bctx) {
    u32 fp, tp;
    const char *fname, *tname;
    u32 fnl, tnl;
    int rc = walk_parent(v, from, flen, &fp, &fname, &fnl);
    if (rc) {
        return rc;
    }
    rc = walk_parent(v, to, tlen, &tp, &tname, &tnl);
    if (rc) {
        return rc;
    }
    if (!fname || !tname) {
        return TFS_E_BUSY;
    }
    FindCtx fsrc;
    rc = dir_find(v, fp, fname, fnl, &fsrc);
    if (rc) {
        return rc;
    }
    TfsInode src;
    rc = inode_get(v, fsrc.ino, &src);
    if (rc) {
        return rc;
    }
    if (src.type == TFS_DIR) {
        rc = contains(v, fsrc.ino, tp, 0); /* never move a directory into itself */
        if (rc < 0) {
            return rc;
        }
        if (rc) {
            return TFS_E_PATH;
        }
    }
    FindCtx fdst;
    rc = dir_find(v, tp, tname, tnl, &fdst);
    if (rc && rc != TFS_E_NOENT) {
        return rc;
    }
    int replace = rc == 0;
    if (replace && fdst.ino == fsrc.ino) {
        /* Same entry (or a case-only change of it): rewrite the name. */
        replace = 0;
    } else if (replace) {
        TfsInode dst;
        rc = inode_get(v, fdst.ino, &dst);
        if (rc) {
            return rc;
        }
        if (dst.type != TFS_FILE || src.type != TFS_FILE) {
            return TFS_E_EXIST; /* only a file replaces a file */
        }
        if (busy && busy(bctx, fdst.ino)) {
            return TFS_E_BUSY;
        }
    }
    rc = begin(v);
    if (rc) {
        return rc;
    }
    if (replace) {
        rc = dir_del(v, tp, &fdst);
        if (rc == 0) {
            rc = inode_free(v, fdst.ino);
        }
    }
    if (rc == 0) {
        /* Re-find the source: the delete above may have changed nothing in
         * its block, but offsets stay valid because entries never move. */
        rc = dir_del(v, fp, &fsrc);
    }
    if (rc == 0) {
        rc = dir_add(v, tp, tname, tnl, fsrc.ino, src.type);
    }
    return finish(v, rc);
}

/* ---------------------------------------------------------- snapshots */

typedef int (*BlkFn)(void *ctx, u64 blk);

/* Calls fn for block b and, for a pointer block (level > 0), every block
 * under it. */
static int tree_each(TfsVol *v, u64 b, int level, BlkFn fn, void *ctx) {
    if (b < 2 || b >= v->blocks) {
        return TFS_E_CORRUPT;
    }
    int rc = fn(ctx, b);
    if (rc || level == 0) {
        return rc;
    }
    const u8 *d;
    rc = get_block(v, b, &d);
    if (rc) {
        return rc;
    }
    u64 *kids = kmalloc(BLK);
    if (!kids) {
        return TFS_E_NOMEM;
    }
    tweak_memcpy(kids, d, BLK);
    for (u32 i = 0; i < TFS_PTRS && rc == 0; i++) {
        if (kids[i]) {
            rc = tree_each(v, kids[i], level - 1, fn, ctx);
        }
    }
    kfree(kids);
    return rc;
}

static int file_each(TfsVol *v, const TfsInode *n, BlkFn fn, void *ctx) {
    for (u32 i = 0; i < TFS_DIRECT; i++) {
        if (n->direct[i]) {
            int rc = tree_each(v, n->direct[i], 0, fn, ctx);
            if (rc) {
                return rc;
            }
        }
    }
    u64 tops[3] = {n->ind, n->dind, n->tind};
    for (int level = 1; level <= 3; level++) {
        if (tops[level - 1]) {
            int rc = tree_each(v, tops[level - 1], level, fn, ctx);
            if (rc) {
                return rc;
            }
        }
    }
    return 0;
}

/* Every block of the tree under an inode table: the table's own blocks and
 * those of every inode in it. */
static int itab_each(TfsVol *v, const TfsInode *itab, BlkFn fn, void *ctx) {
    int rc = file_each(v, itab, fn, ctx);
    if (rc) {
        return rc;
    }
    TfsInode *blk = kmalloc(BLK);
    if (!blk) {
        return TFS_E_NOMEM;
    }
    for (u64 fb = 0; rc == 0 && fb < itab->size / BLK; fb++) {
        u64 b = 0;
        const u8 *d;
        rc = file_map(v, itab, fb, &b);
        if (rc == 0 && !b) {
            rc = TFS_E_CORRUPT;
        }
        if (rc == 0) {
            rc = get_block(v, b, &d);
        }
        if (rc) {
            break;
        }
        tweak_memcpy(blk, d, BLK);
        for (u32 i = 0; i < TFS_INODES_PER_BLOCK && rc == 0; i++) {
            if (fb == 0 && i == 0) {
                continue; /* inode 0 is never used */
            }
            if (blk[i].type == TFS_FILE || blk[i].type == TFS_DIR) {
                rc = file_each(v, &blk[i], fn, ctx);
            }
        }
    }
    kfree(blk);
    return rc;
}

static u64 snap_slots(const TfsVol *v) {
    return v->sb.snaps.type == TFS_FILE ? v->sb.snaps.size / sizeof(TfsSnap) : 0;
}

static int snap_get(TfsVol *v, u64 slot, TfsSnap *out) {
    u64 b = 0;
    int rc = file_map(v, &v->sb.snaps, slot / TFS_SNAPS_PER_BLOCK, &b);
    if (rc) {
        return rc;
    }
    if (!b) {
        tweak_memset(out, 0, sizeof(*out));
        return 0;
    }
    const u8 *d;
    rc = get_block(v, b, &d);
    if (rc) {
        return rc;
    }
    tweak_memcpy(out, d + (slot % TFS_SNAPS_PER_BLOCK) * sizeof(TfsSnap), sizeof(TfsSnap));
    return 0;
}

static int snap_put(TfsVol *v, u64 slot, const TfsSnap *in) {
    u8 *buf;
    int rc = file_map_write(v, &v->sb.snaps, slot / TFS_SNAPS_PER_BLOCK, &buf);
    if (rc) {
        return rc;
    }
    tweak_memcpy(buf + (slot % TFS_SNAPS_PER_BLOCK) * sizeof(TfsSnap), in, sizeof(TfsSnap));
    return 0;
}

/* Slot of snapshot `id`, or of the one named name/len when name != 0. */
static int snap_find(TfsVol *v, u64 id, const char *name, u64 len, u64 *slot, TfsSnap *out) {
    for (u64 i = 0; i < snap_slots(v); i++) {
        int rc = snap_get(v, i, out);
        if (rc) {
            return rc;
        }
        if (out->id && (name ? name_eq((const u8 *)out->name, out->name_len, name, (u32)len) : out->id == id)) {
            *slot = i;
            return 0;
        }
    }
    return TFS_E_NOENT;
}

static void snap_info(const TfsVol *v, const TfsSnap *s, TfsSnapInfo *out) {
    tweak_memset(out, 0, sizeof(*out));
    out->id = s->id;
    out->generation = s->generation;
    out->time = s->time;
    out->blocks = s->blocks;
    tweak_memcpy(out->name, s->name, s->name_len < 64 ? s->name_len : 63);
    out->scheduled = v->sb.rollback_to == s->id;
    out->trial = v->sb.trial_snap == s->id;
    out->trial_left = out->trial ? v->sb.trial_left : 0;
}

int tfs_snap_list(TfsVol *v, u32 index, TfsSnapInfo *out) {
    u32 seen = 0;
    TfsSnap s;
    for (u64 i = 0; i < snap_slots(v); i++) {
        int rc = snap_get(v, i, &s);
        if (rc) {
            return rc;
        }
        if (s.id && seen++ == index) {
            snap_info(v, &s, out);
            return 1;
        }
    }
    return 0;
}

int tfs_snap_find(TfsVol *v, const char *name, u64 len, TfsSnapInfo *out) {
    if (!name_ok(name, len) || len > TFS_SNAP_NAME_MAX) {
        return TFS_E_PATH;
    }
    u64 slot;
    TfsSnap s;
    int rc = snap_find(v, 0, name, len, &slot, &s);
    if (rc == 0) {
        snap_info(v, &s, out);
    }
    return rc;
}

typedef struct {
    TfsVol *v;
    u64 count;
} HoldCtx;

static int hold_fn(void *ctx, u64 blk) {
    HoldCtx *h = ctx;
    u8 *buf;
    int rc = file_map_write(h->v, &h->v->sb.held, blk / BITS_PER_BLOCK, &buf);
    if (rc) {
        return rc;
    }
    u64 bit = blk % BITS_PER_BLOCK;
    buf[bit / 8] |= (u8)(1u << (bit % 8));
    h->count++;
    return 0;
}

int tfs_snap_create(TfsVol *v, const char *name, u64 len, u64 *id) {
    {
        int src = tfs_sync(v); /* batched writes first: these work on committed state */
        if (src) {
            return src;
        }
    }
    if (!name_ok(name, len) || len > TFS_SNAP_NAME_MAX) {
        return TFS_E_PATH;
    }
    u64 slot = 0;
    TfsSnap s;
    int rc = snap_find(v, 0, name, len, &slot, &s);
    if (rc == 0) {
        return TFS_E_EXIST;
    }
    if (rc != TFS_E_NOENT) {
        return rc;
    }
    if (v->sb.snap_count >= TFS_SNAP_MAX) {
        return TFS_E_NOSPC;
    }
    rc = begin(v);
    if (rc) {
        return rc;
    }
    /* Hold every block of the live tree. The tree is not changed in this
     * transaction, so the snapshot references committed blocks only. */
    if (v->sb.held.type != TFS_FILE) {
        tweak_memset(&v->sb.held, 0, sizeof(TfsInode));
        v->sb.held.type = TFS_FILE;
        v->sb.held.links = 1;
        v->sb.held.size = v->sb.bmap.size;
    }
    HoldCtx h = {v, 0};
    rc = itab_each(v, &v->sb.itab, hold_fn, &h);
    /* A free slot, else a new one at the end of the table. */
    if (rc == 0 && v->sb.snaps.type != TFS_FILE) {
        tweak_memset(&v->sb.snaps, 0, sizeof(TfsInode));
        v->sb.snaps.type = TFS_FILE;
        v->sb.snaps.links = 1;
    }
    for (slot = 0; rc == 0 && slot < snap_slots(v); slot++) {
        rc = snap_get(v, slot, &s);
        if (rc == 0 && s.id == 0) {
            break;
        }
    }
    if (rc == 0 && slot == snap_slots(v)) {
        u8 *buf;
        rc = file_map_write(v, &v->sb.snaps, slot / TFS_SNAPS_PER_BLOCK, &buf);
        if (rc == 0) {
            tweak_memset(buf, 0, BLK);
            v->sb.snaps.size += BLK;
        }
    }
    if (rc == 0) {
        tweak_memset(&s, 0, sizeof(s));
        s.id = v->sb.snap_next ? v->sb.snap_next : 1;
        s.generation = v->committed.generation + 1;
        s.time = now(v);
        s.blocks = h.count;
        s.inode_hint = v->sb.inode_hint;
        s.name_len = (u16)len;
        tweak_memcpy(s.name, name, len);
        s.itab = v->sb.itab;
        rc = snap_put(v, slot, &s);
    }
    if (rc == 0) {
        v->sb.snap_next = s.id + 1;
        v->sb.snap_count++;
        v->sb.version = TFS_VERSION;
        v->sb.snaps.mtime = now(v);
    }
    rc = finish_now(v, rc);
    if (rc == 0 && id) {
        *id = s.id;
    }
    return rc;
}

/* An in-memory block set, one bit per block. */
typedef struct {
    u8 *bits;
    u64 count;
} BlkSet;

static int set_fn(void *ctx, u64 blk) {
    BlkSet *s = ctx;
    if (!(s->bits[blk / 8] & (1u << (blk % 8)))) {
        s->bits[blk / 8] |= (u8)(1u << (blk % 8));
        s->count++;
    }
    return 0;
}

int tfs_snap_delete(TfsVol *v, u64 id) {
    {
        int src = tfs_sync(v); /* batched writes first: these work on committed state */
        if (src) {
            return src;
        }
    }
    u64 slot;
    TfsSnap s;
    int rc = snap_find(v, id, 0, 0, &slot, &s);
    if (rc) {
        return rc;
    }
    if (v->sb.rollback_to == id || v->sb.trial_snap == id) {
        return TFS_E_BUSY; /* cancel the scheduled rollback or the trial first */
    }
    rc = begin(v);
    if (rc) {
        return rc;
    }
    u64 bytes = (v->blocks + 7) / 8;
    BlkSet live = {kmalloc(bytes), 0}, keep = {kmalloc(bytes), 0};
    u8 *old = kmalloc(BLK);
    if (!live.bits || !keep.bits || !old) {
        rc = TFS_E_NOMEM;
    } else {
        tweak_memset(live.bits, 0, bytes);
        tweak_memset(keep.bits, 0, bytes);
    }
    /* What stays referenced: the live tree, and the other snapshots. */
    if (rc == 0) {
        rc = itab_each(v, &v->sb.itab, set_fn, &live);
    }
    TfsSnap o;
    for (u64 i = 0; rc == 0 && i < snap_slots(v); i++) {
        rc = snap_get(v, i, &o);
        if (rc == 0 && o.id && i != slot) {
            rc = itab_each(v, &o.itab, set_fn, &keep);
        }
    }
    /* Free what only this snapshot held; rebuild `held` from the rest. */
    TfsInode held_old = v->sb.held;
    for (u64 fb = 0; rc == 0 && fb < (held_old.size + BLK - 1) / BLK; fb++) {
        u64 hb = 0;
        const u8 *d;
        rc = file_map(v, &held_old, fb, &hb);
        if (rc || !hb) {
            continue;
        }
        rc = get_block(v, hb, &d);
        if (rc) {
            break;
        }
        tweak_memcpy(old, d, BLK);
        for (u64 bit = 0; rc == 0 && bit < BITS_PER_BLOCK; bit++) {
            u64 b = fb * BITS_PER_BLOCK + bit;
            if (b >= v->blocks) {
                break;
            }
            if (!(old[bit / 8] & (1u << (bit % 8))) || (keep.bits[b / 8] & (1u << (b % 8))) ||
                (live.bits[b / 8] & (1u << (b % 8)))) {
                continue;
            }
            rc = release_block(v, b);
        }
    }
    if (rc == 0) {
        rc = shrink(v, &v->sb.held, 0);
    }
    if (rc == 0 && keep.count) {
        v->sb.held.size = v->sb.bmap.size;
        for (u64 fb = 0; rc == 0 && fb < (v->sb.held.size + BLK - 1) / BLK; fb++) {
            const u8 *src = keep.bits + fb * BLK;
            u64 n = bytes - fb * BLK < BLK ? bytes - fb * BLK : BLK;
            int any = 0;
            for (u64 i = 0; i < n && !any; i++) {
                any = src[i] != 0;
            }
            if (any) {
                u8 *buf;
                rc = file_map_write(v, &v->sb.held, fb, &buf);
                if (rc == 0) {
                    tweak_memset(buf, 0, BLK);
                    tweak_memcpy(buf, src, n);
                }
            }
        }
    } else if (rc == 0) {
        tweak_memset(&v->sb.held, 0, sizeof(TfsInode)); /* no snapshot left */
    }
    if (rc == 0) {
        tweak_memset(&o, 0, sizeof(o));
        rc = snap_put(v, slot, &o);
        v->sb.snap_count--;
        v->sb.snaps.mtime = now(v);
    }
    if (rc == 0 && v->sb.snap_count == 0) {
        rc = shrink(v, &v->sb.snaps, 0);
        tweak_memset(&v->sb.snaps, 0, sizeof(TfsInode));
    }
    kfree(live.bits);
    kfree(keep.bits);
    kfree(old);
    return finish_now(v, rc);
}

static int drop_fn(void *ctx, u64 blk) {
    TfsVol *v = ctx;
    int held = 0;
    int rc = held_get(v, blk, &held);
    return rc ? rc : held ? 0 : release_block(v, blk);
}

int tfs_snap_rollback(TfsVol *v, u64 id) {
    {
        int src = tfs_sync(v); /* batched writes first: these work on committed state */
        if (src) {
            return src;
        }
    }
    u64 slot;
    TfsSnap s;
    int rc = snap_find(v, id, 0, 0, &slot, &s);
    if (rc) {
        return rc;
    }
    rc = begin(v);
    if (rc) {
        return rc;
    }
    /* Release the live tree (what a snapshot holds stays), then adopt the
     * snapshot's. Its blocks are all held, so later changes copy them. */
    rc = itab_each(v, &v->sb.itab, drop_fn, v);
    if (rc == 0) {
        v->sb.itab = s.itab;
        v->sb.inode_hint = s.inode_hint;
        v->sb.rollback_to = 0;
        v->sb.trial_snap = 0; /* the state a trial was testing is gone */
        v->sb.trial_left = 0;
    }
    return finish_now(v, rc);
}

int tfs_snap_schedule(TfsVol *v, u64 id) {
    {
        int src = tfs_sync(v); /* batched writes first: these work on committed state */
        if (src) {
            return src;
        }
    }
    if (id) {
        u64 slot;
        TfsSnap s;
        int rc = snap_find(v, id, 0, 0, &slot, &s);
        if (rc) {
            return rc;
        }
    }
    if (v->sb.rollback_to == id) {
        return 0;
    }
    int rc = begin(v);
    if (rc) {
        return rc;
    }
    v->sb.rollback_to = id;
    return commit(v);
}

int tfs_snap_trial(TfsVol *v, u64 id, u32 boots) {
    {
        int src = tfs_sync(v); /* batched writes first: these work on committed state */
        if (src) {
            return src;
        }
    }
    if (id) {
        if (boots == 0 || boots > TFS_TRIAL_MAX) {
            return TFS_E_PATH;
        }
        u64 slot;
        TfsSnap s;
        int rc = snap_find(v, id, 0, 0, &slot, &s);
        if (rc) {
            return rc;
        }
    } else {
        boots = 0;
    }
    if (v->sb.trial_snap == id && v->sb.trial_left == boots) {
        return 0;
    }
    int rc = begin(v);
    if (rc) {
        return rc;
    }
    v->sb.trial_snap = id;
    v->sb.trial_left = boots;
    return commit(v);
}

int tfs_boot_confirm(TfsVol *v) {
    {
        int src = tfs_sync(v); /* batched writes first: these work on committed state */
        if (src) {
            return src;
        }
    }
    if (!v->sb.trial_snap) {
        return 0;
    }
    int rc = tfs_snap_trial(v, 0, 0);
    return rc ? rc : 1;
}

/* -------------------------------------------------------------- mount */

static int super_ok(const TfsSuper *s, u64 blocks) {
    if (tweak_memcmp(s->magic, TFS_MAGIC, 8) != 0 || (s->version != 1 && s->version != TFS_VERSION) ||
        s->block_size != TFS_BLOCK ||
        s->blocks < 8 || s->blocks > blocks || s->free_blocks > s->blocks) {
        return 0;
    }
    if (tfs_crc32(s, TFS_BLOCK - 4) != s->crc) {
        return 0;
    }
    if (s->itab.type != TFS_FILE || s->bmap.type != TFS_FILE || s->itab.size % TFS_BLOCK ||
        s->itab.size < TFS_BLOCK || s->bmap.size * 8 < s->blocks) {
        return 0;
    }
    /* v2 fields: none in v1; a held map as large as the bitmap. */
    if (s->version == 1 && (s->held.type || s->snaps.type || s->snap_count || s->rollback_to || s->snap_next ||
                            s->trial_snap || s->trial_left)) {
        return 0;
    }
    if ((s->held.type && (s->held.type != TFS_FILE || s->held.size != s->bmap.size)) ||
        (s->snaps.type && (s->snaps.type != TFS_FILE || s->snaps.size % TFS_BLOCK)) || s->snap_count > TFS_SNAP_MAX ||
        (s->snap_count && (!s->held.type || !s->snaps.type)) || s->trial_left > TFS_TRIAL_MAX) {
        return 0;
    }
    return 1;
}

int tfs_mount(TfsVol *v, const TfsDev *dev, u64 base, u64 sectors, int writable) {
    tweak_memset(v, 0, sizeof(*v));
    v->dev = *dev;
    v->base = base;
    v->blocks = sectors / TFS_SECTORS_PER_BLOCK;
#ifdef TFS_BATCH_TEST
    v->batch_max = TFS_BATCH_TEST; /* host tests: every suite with batching on */
#endif
    if (v->blocks < 8) {
        return TFS_E_NOTTFS;
    }
    TfsSuper *s = kmalloc(sizeof(TfsSuper) * 2);
    if (!s) {
        return TFS_E_NOMEM;
    }
    int ok[2];
    for (int i = 0; i < 2; i++) {
        ok[i] = dev->read(dev->ctx, base + (u64)i * TFS_SECTORS_PER_BLOCK, TFS_SECTORS_PER_BLOCK, &s[i]) == 0 &&
                super_ok(&s[i], v->blocks);
    }
    int pick = ok[0] && ok[1] ? (s[1].generation > s[0].generation) : ok[1] ? 1 : ok[0] ? 0 : -1;
    if (pick < 0) {
        kfree(s);
        return TFS_E_NOTTFS;
    }
    v->sb = s[pick];
    kfree(s);
    v->committed = v->sb;
    v->blocks = v->sb.blocks;
    v->writable = writable && dev->write != 0;
    for (u32 i = 0; i < 4; i++) {
        v->cache_blk[i] = ~0ULL;
    }
    bc_init(v);
    /* The root must exist and be a directory. */
    TfsInode root;
    if (inode_get(v, TFS_ROOT_INO, &root) != 0 || root.type != TFS_DIR) {
        tfs_unmount(v);
        return TFS_E_CORRUPT;
    }
    /* A rollback scheduled by the last boot happens before anything reads
     * the volume. On failure the volume stays as it was (still scheduled
     * unless the snapshot is gone). */
    /* A trial with no boots left was never confirmed: it falls back. Else
     * this boot uses one up (committed before anything runs, so a boot that
     * hangs or crashes still counts). */
    v->boot_trial_left = -1;
    u64 back = v->sb.rollback_to;
    if (v->writable && !back && v->sb.trial_snap) {
        if (v->sb.trial_left == 0) {
            back = v->sb.trial_snap;
            v->boot_trial_failed = 1;
        } else if (begin(v) == 0) {
            v->sb.trial_left--;
            if (commit(v) == 0) {
                v->boot_trial_left = (int)v->sb.trial_left;
            }
        }
    }
    if (v->writable && back) {
        v->boot_rollback = back;
        int rc = tfs_snap_rollback(v, back);
        if (rc == TFS_E_NOENT) {
            tfs_snap_schedule(v, 0);
            tfs_snap_trial(v, 0, 0);
        }
        v->boot_rollback_rc = rc;
        if (inode_get(v, TFS_ROOT_INO, &root) != 0 || root.type != TFS_DIR) {
            tfs_unmount(v);
            return TFS_E_CORRUPT;
        }
    }
    return 0;
}

void tfs_unmount(TfsVol *v) {
    tfs_sync(v);
    txn_clear(v);
    bc_free(v);
    for (u32 i = 0; i < 4; i++) {
        kfree(v->cache_data[i]);
        v->cache_data[i] = 0;
    }
}

/* -------------------------------------------------------------- fsck */

typedef struct {
    TfsVol *v;
    u8 *used;
    u64 nused;
    const char *why;
} Fsck;

static int mark(Fsck *c, u64 b) {
    if (b < 2 || b >= c->v->blocks) {
        c->why = "block out of range";
        return TFS_E_CORRUPT;
    }
    if (c->used[b / 8] & (1u << (b % 8))) {
        c->why = "block used twice";
        return TFS_E_CORRUPT;
    }
    c->used[b / 8] |= (u8)(1u << (b % 8));
    c->nused++;
    return 0;
}

/* Marks a subtree; *maxfb tracks the highest mapped file block + 1. */
static int mark_tree(Fsck *c, u64 b, int level, u64 first, u64 *maxfb) {
    int rc = mark(c, b);
    if (rc || level == 0) {
        if (!rc && first + 1 > *maxfb) {
            *maxfb = first + 1;
        }
        return rc;
    }
    const u8 *d;
    rc = get_block(c->v, b, &d);
    if (rc) {
        return rc;
    }
    u64 *kids = kmalloc(BLK);
    if (!kids) {
        return TFS_E_NOMEM;
    }
    tweak_memcpy(kids, d, BLK);
    for (u32 i = 0; i < TFS_PTRS && rc == 0; i++) {
        if (kids[i]) {
            rc = mark_tree(c, kids[i], level - 1, first + i * ptrs_at(level - 1), maxfb);
        }
    }
    kfree(kids);
    return rc;
}

static int mark_file(Fsck *c, const TfsInode *n, u64 *maxfb) {
    *maxfb = 0;
    for (u32 i = 0; i < TFS_DIRECT; i++) {
        if (n->direct[i]) {
            int rc = mark_tree(c, n->direct[i], 0, i, maxfb);
            if (rc) {
                return rc;
            }
        }
    }
    u64 first = TFS_DIRECT;
    u64 tops[3] = {n->ind, n->dind, n->tind};
    for (int level = 1; level <= 3; level++) {
        if (tops[level - 1]) {
            int rc = mark_tree(c, tops[level - 1], level, first, maxfb);
            if (rc) {
                return rc;
            }
        }
        first += ptrs_at(level);
    }
    return 0;
}

typedef struct {
    TfsVol *v;
    u32 *refs;
    u64 ninodes;
    int bad;
} RefCtx;

static int ref_fn(void *ctx, u64 bi, u32 off, const DirEnt *e, const u8 *name) {
    (void)bi, (void)off;
    RefCtx *r = ctx;
    if (!e->ino) {
        return 0;
    }
    if (e->ino >= r->ninodes || e->ino == TFS_ROOT_INO || !name_ok((const char *)name, e->name_len)) {
        r->bad = 1;
        return 1;
    }
    r->refs[e->ino]++;
    return 0;
}

static int bit(const u8 *bits, u64 b) {
    return (bits[b / 8] >> (b % 8)) & 1;
}

/* Checks the tree under an inode table (the live one or a snapshot's),
 * marking its blocks in c->used. Counts go to out when it is not null. */
static int check_itab(Fsck *c, const TfsInode *itab, TfsCheck *out) {
    TfsVol *v = c->v;
    if (itab->type != TFS_FILE || itab->size % BLK || itab->size < BLK ||
        itab->size / TFS_INODE_BYTES > TFS_MAX_INODES) {
        c->why = "bad inode table inode";
        return TFS_E_CORRUPT;
    }
    u64 maxfb = 0;
    int rc = mark_file(c, itab, &maxfb);
    if (!rc && maxfb * BLK > itab->size) {
        c->why = "inode table maps past its size", rc = TFS_E_CORRUPT;
    }
    if (rc) {
        return rc;
    }
    u64 ninodes = itab->size / TFS_INODE_BYTES;
    u32 *refs = kmalloc(ninodes * sizeof(u32));
    if (!refs) {
        return TFS_E_NOMEM;
    }
    tweak_memset(refs, 0, ninodes * sizeof(u32));
    TfsInode n;
    for (u32 ino = 1; !rc && ino < ninodes; ino++) {
        rc = inode_get_in(v, itab, ino, &n);
        if (rc) {
            break;
        }
        if (n.type == TFS_FREE) {
            continue;
        }
        if (n.type != TFS_FILE && n.type != TFS_DIR) {
            c->why = "bad inode type", rc = TFS_E_CORRUPT;
            break;
        }
        rc = mark_file(c, &n, &maxfb);
        if (rc) {
            break;
        }
        if (maxfb * BLK > ((n.size + BLK - 1) / BLK) * BLK) {
            c->why = "file maps blocks past its size", rc = TFS_E_CORRUPT;
            break;
        }
        if (n.type == TFS_DIR) {
            if (out) {
                out->dirs++;
            }
            RefCtx r = {v, refs, ninodes, 0};
            rc = dir_walk(v, &n, ref_fn, &r);
            if (rc < 0) {
                c->why = "bad directory block";
                break;
            }
            rc = 0;
            if (r.bad) {
                c->why = "bad directory entry", rc = TFS_E_CORRUPT;
                break;
            }
        } else if (out) {
            out->files++;
            out->bytes += n.size;
        }
    }
    for (u32 ino = 1; !rc && ino < ninodes; ino++) {
        rc = inode_get_in(v, itab, ino, &n);
        if (rc) {
            break;
        }
        u32 want = ino == TFS_ROOT_INO ? 0 : n.type == TFS_FREE ? 0 : 1;
        if (refs[ino] != want || (n.type != TFS_FREE && ino != TFS_ROOT_INO && n.links != 1)) {
            c->why = refs[ino] > want ? "inode named twice or free inode named" : "unreachable inode";
            rc = TFS_E_CORRUPT;
        }
    }
    if (!rc) {
        rc = inode_get_in(v, itab, TFS_ROOT_INO, &n);
        if (!rc && n.type != TFS_DIR) {
            c->why = "root is not a directory", rc = TFS_E_CORRUPT;
        }
    }
    kfree(refs);
    return rc;
}

/* The snapshot table: valid records, and every snapshot's tree checked on
 * its own (snapshots share blocks with each other and the live tree). Their
 * union goes to `held`. */
static int check_snaps(Fsck *c, u8 *held, TfsCheck *out) {
    TfsVol *v = c->v;
    u64 bytes = (v->blocks + 7) / 8;
    Fsck sc = {v, kmalloc(bytes), 0, 0};
    if (!sc.used) {
        return TFS_E_NOMEM;
    }
    int rc = 0, sched = 0, trial = 0;
    u64 count = 0;
    TfsSnap s, t;
    for (u64 i = 0; !rc && i < snap_slots(v); i++) {
        rc = snap_get(v, i, &s);
        if (rc || !s.id) {
            continue;
        }
        count++;
        sched |= s.id == v->sb.rollback_to;
        trial |= s.id == v->sb.trial_snap;
        if (s.id >= v->sb.snap_next || s.name_len == 0 || s.name_len > TFS_SNAP_NAME_MAX ||
            !name_ok(s.name, s.name_len) || s.generation > v->sb.generation) {
            c->why = "bad snapshot record", rc = TFS_E_CORRUPT;
            break;
        }
        for (u64 j = 0; !rc && j < i; j++) {
            rc = snap_get(v, j, &t);
            if (!rc && t.id && (t.id == s.id || name_eq((const u8 *)t.name, t.name_len, s.name, s.name_len))) {
                c->why = "duplicate snapshot", rc = TFS_E_CORRUPT;
            }
        }
        if (rc) {
            break;
        }
        tweak_memset(sc.used, 0, bytes);
        sc.nused = 0;
        rc = check_itab(&sc, &s.itab, 0);
        if (rc) {
            c->why = sc.why ? sc.why : "bad snapshot tree";
            break;
        }
        for (u64 k = 0; k < bytes; k++) {
            held[k] |= sc.used[k];
        }
    }
    kfree(sc.used);
    if (!rc && count != v->sb.snap_count) {
        c->why = "snapshot count is wrong", rc = TFS_E_CORRUPT;
    }
    if (!rc && v->sb.rollback_to && !sched) {
        c->why = "rollback scheduled to a missing snapshot", rc = TFS_E_CORRUPT;
    }
    if (!rc && ((v->sb.trial_snap && !trial) || (!v->sb.trial_snap && v->sb.trial_left))) {
        c->why = "trial names a missing snapshot", rc = TFS_E_CORRUPT;
    }
    out->snapshots = count;
    return rc;
}

int tfs_fsck(TfsVol *v, TfsCheck *out) {
    tweak_memset(out, 0, sizeof(*out));
    tfs_sync(v);
    if (v->in_txn) {
        out->why = "transaction open";
        return TFS_E_CORRUPT;
    }
    u64 bytes = (v->blocks + 7) / 8;
    Fsck c = {v, kmalloc(bytes), 0, 0};
    u8 *held = kmalloc(bytes);
    int rc = c.used && held ? 0 : TFS_E_NOMEM;
    if (rc) {
        kfree(c.used);
        kfree(held);
        return rc;
    }
    tweak_memset(c.used, 0, bytes);
    tweak_memset(held, 0, bytes);
    c.used[0] |= 3; /* the superblocks */
    c.nused = 2;
    rc = check_itab(&c, &v->sb.itab, out);
    u64 maxfb = 0;
    if (!rc) {
        rc = mark_file(&c, &v->sb.bmap, &maxfb);
    }
    if (!rc && v->sb.held.type) {
        rc = mark_file(&c, &v->sb.held, &maxfb);
    }
    if (!rc && v->sb.snaps.type) {
        rc = mark_file(&c, &v->sb.snaps, &maxfb);
        if (!rc && maxfb * BLK > v->sb.snaps.size) {
            c.why = "snapshot table maps past its size", rc = TFS_E_CORRUPT;
        }
    }
    if (!rc) {
        rc = check_snaps(&c, held, out);
    }
    /* `held` marks exactly the snapshots' blocks; the bitmap marks the live
     * tree and the held blocks. */
    u64 used = 0;
    for (u64 b = 2; !rc && b < v->blocks; b++) {
        int set = 0, h = 0;
        rc = held_get(v, b, &h);
        if (!rc && h != bit(held, b)) {
            c.why = h ? "held map marks a block no snapshot uses" : "held map misses a snapshot block";
            rc = TFS_E_CORRUPT;
        }
        if (!rc) {
            rc = bitmap_get(v, b, &set);
        }
        int want = bit(c.used, b) | bit(held, b);
        if (!rc && set != want) {
            c.why = set ? "bitmap marks a free block" : "bitmap misses a used block", rc = TFS_E_CORRUPT;
        }
        used += want;
        out->held_blocks += bit(held, b);
    }
    if (!rc && v->sb.free_blocks != v->blocks - 2 - used) {
        c.why = "free count is wrong", rc = TFS_E_CORRUPT;
    }
    out->used_blocks = used + 2;
    out->why = c.why ? c.why : rc ? tfs_strerror(rc) : 0;
    kfree(c.used);
    kfree(held);
    return rc;
}

/* -------------------------------------------------------------- misc */

u32 tfs_crc32(const void *data, u64 len) {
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

const char *tfs_strerror(int err) {
    switch (err) {
    case TFS_OK:
        return "ok";
    case TFS_E_NOENT:
        return "not found";
    case TFS_E_PATH:
        return "bad path";
    case TFS_E_IO:
        return "I/O error";
    case TFS_E_CORRUPT:
        return "corrupt";
    case TFS_E_NOTTFS:
        return "not TweakFS";
    case TFS_E_EXIST:
        return "exists";
    case TFS_E_NOSPC:
        return "no space";
    case TFS_E_NOTEMPTY:
        return "directory not empty";
    case TFS_E_ISDIR:
        return "is a directory";
    case TFS_E_NOTDIR:
        return "not a directory";
    case TFS_E_ROFS:
        return "read-only";
    case TFS_E_NOMEM:
        return "out of memory";
    case TFS_E_BUSY:
        return "busy";
    default:
        return "unknown";
    }
}

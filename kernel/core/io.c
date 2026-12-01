#include "tweak/io.h"
#include "tweak/arch.h"
#include "tweak/heap.h"
#include "tweak/panic.h"
#include "tweak/string.h"
#include "tweak/syscall.h"
#include "tweak/usercopy.h"
#include "tweak/userva.h"
#include "tweak/volume.h"

/* See include/tweak/io.h for the model. Files and completion queues live in
 * bounded static pools, like events and semaphores. */

static KFile g_file[FILE_CAP];
/* Bounce buffer between a volume read and the user copy (UP: one caller). */
/* Volume reads stream through this; 256 KiB (0.20.2, was 4 KiB) so TweakFS
 * can read runs of blocks in one device request. From the heap on first
 * use: the kernel's static size is bounded by the UEFI loader. */
#define BOUNCE_BYTES (256u << 10)
static u8 g_bounce_small[4096];
static u8 *g_bounce_big;
static u8 *bounce(u64 *cap) {
    if (!g_bounce_big) {
        g_bounce_big = kmalloc(BOUNCE_BYTES);
    }
    *cap = g_bounce_big ? BOUNCE_BYTES : sizeof(g_bounce_small);
    return g_bounce_big ? g_bounce_big : g_bounce_small;
}
static KCompletion g_completion[COMPLETION_CAP];

/* --------------------------------------------------------------- files */

static void file_destroy(KObject *o) {
    KFile *f = (KFile *)o;
    if (f->data) {
        kfree(f->data);
    }
    tweak_memset(f, 0, sizeof(*f));
}

static const KObjectOps g_file_ops = {file_destroy, 0, 0};

KFile *file_create(u64 initial, u64 cap, int *err) {
    if (cap == 0 || cap > FILE_MAX_BYTES || initial > cap) {
        *err = -TWEAK_ERR_INVAL;
        return 0;
    }
    *err = -TWEAK_ERR_NOMEM;
    KFile *f = 0;
    for (int i = 0; i < FILE_CAP && !f; i++) {
        if (g_file[i].obj.refs == 0) {
            f = &g_file[i];
        }
    }
    if (!f) {
        return 0;
    }
    u8 *data = kmalloc(cap);
    if (!data) {
        return 0;
    }
    tweak_memset(data, 0, cap);
    tweak_memset(f, 0, sizeof(*f));
    kobj_init(&f->obj, KOBJ_FILE, &g_file_ops, KOBJ_REF_MAX);
    f->data = data;
    f->size = initial;
    f->cap = cap;
    f->backend = FILE_RAM;
    *err = 0;
    return f;
}

static KFile *file_slot(void) {
    for (int i = 0; i < FILE_CAP; i++) {
        if (g_file[i].obj.refs == 0) {
            return &g_file[i];
        }
    }
    return 0;
}

KFile *file_open_volume(u32 volume, const char *path, u64 len, u32 flags, int *err) {
    Volume *v = volume_get(volume);
    if (!v) {
        *err = -TWEAK_ERR_NOENT;
        return 0;
    }
    if ((flags & ~(u32)(TWEAK_OPEN_WRITE | TWEAK_OPEN_CREATE | TWEAK_OPEN_TRUNCATE | TWEAK_OPEN_EXCLUSIVE)) ||
        ((flags & (TWEAK_OPEN_CREATE | TWEAK_OPEN_TRUNCATE)) && !(flags & TWEAK_OPEN_WRITE)) ||
        ((flags & TWEAK_OPEN_EXCLUSIVE) && !(flags & TWEAK_OPEN_CREATE))) {
        *err = -TWEAK_ERR_INVAL;
        return 0;
    }
    if ((flags & TWEAK_OPEN_WRITE) && !volume_writable(v)) {
        *err = -TWEAK_ERR_PERM;
        return 0;
    }
    KFile *f = file_slot();
    if (!f) {
        *err = -TWEAK_ERR_NOMEM;
        return 0;
    }
    if (v->kind == VOL_FAT) {
        FatNode node;
        int rc = fat_lookup(&v->fat, path, len, &node);
        if (rc != FAT_OK || node.is_dir) {
            *err = rc != FAT_OK ? volume_errno(rc) : -TWEAK_ERR_INVAL;
            return 0;
        }
        tweak_memset(f, 0, sizeof(*f));
        kobj_init(&f->obj, KOBJ_FILE, &g_file_ops, KOBJ_REF_MAX);
        f->backend = FILE_VOLUME;
        f->volume = volume;
        f->node = node;
        f->size = node.size;
        f->cap = node.size;
        *err = 0;
        return f;
    }
    TfsStat st;
    int rc = (flags & TWEAK_OPEN_CREATE)
                 ? tfs_create(v->tfs, path, len, TFS_FILE, (flags & TWEAK_OPEN_EXCLUSIVE) != 0, &st)
                 : tfs_lookup(v->tfs, path, len, &st);
    if (rc == 0 && st.type != TFS_FILE) {
        rc = TFS_E_ISDIR;
    }
    if (rc == 0 && (flags & TWEAK_OPEN_TRUNCATE) && st.size) {
        rc = tfs_truncate(v->tfs, st.ino, 0);
        st.size = 0;
    }
    if (rc) {
        *err = volume_tfs_errno(rc);
        return 0;
    }
    tweak_memset(f, 0, sizeof(*f));
    kobj_init(&f->obj, KOBJ_FILE, &g_file_ops, KOBJ_REF_MAX);
    f->backend = FILE_TFS;
    f->volume = volume;
    f->ino = st.ino;
    f->size = st.size;
    f->cap = st.size;
    *err = 0;
    return f;
}

int file_tfs_open(u32 volume, u32 ino) {
    for (int i = 0; i < FILE_CAP; i++) {
        const KFile *f = &g_file[i];
        if (f->obj.refs && f->backend == FILE_TFS && f->volume == volume && (ino == 0 || f->ino == ino)) {
            return 1;
        }
    }
    return 0;
}

/* Current size: TweakFS files change under other handles. */
static u64 file_size(KFile *f) {
    if (f->backend == FILE_TFS) {
        Volume *v = volume_get(f->volume);
        TfsStat st;
        if (v && tfs_stat(v->tfs, f->ino, &st) == 0) {
            f->size = f->cap = st.size;
        }
    }
    return f->size;
}

int file_set_size(KFile *f, u64 size) {
    if (f->backend == FILE_RAM) {
        if (size > f->cap) {
            return -TWEAK_ERR_NOMEM;
        }
        if (size > f->size) {
            tweak_memset(f->data + f->size, 0, size - f->size);
        }
        f->size = size;
        return 0;
    }
    if (f->backend != FILE_TFS) {
        return -TWEAK_ERR_PERM;
    }
    Volume *v = volume_get(f->volume);
    int rc = v ? tfs_truncate(v->tfs, f->ino, size) : TFS_E_IO;
    return rc ? volume_tfs_errno(rc) : 0;
}

i64 file_read_kernel(KFile *f, u64 offset, void *buf, u64 len) {
    u64 size = file_size(f);
    if (offset >= size || len == 0) {
        return 0;
    }
    if (len > size - offset) {
        len = size - offset;
    }
    if (f->backend == FILE_RAM) {
        tweak_memcpy(buf, f->data + offset, len);
        return (i64)len;
    }
    Volume *v = volume_get(f->volume);
    if (!v) {
        return -TWEAK_ERR_IO;
    }
    if (f->backend == FILE_TFS) {
        i64 got = tfs_read(v->tfs, f->ino, offset, buf, len);
        return got < 0 ? volume_tfs_errno((int)got) : got;
    }
    i64 got = fat_read(&v->fat, &f->node, offset, buf, len);
    return got < 0 ? volume_errno((int)got) : got;
}

/* Reads [offset, offset+len) of the file, clamped to the current size, into
 * user memory. Returns the number of bytes copied (0 at or past EOF). */
i64 file_read(KFile *f, u64 cr3, u64 user, u64 len, u64 offset) {
    if (!f) {
        return -TWEAK_ERR_BADH;
    }
    if (len > FILE_MAX_BYTES) {
        return -TWEAK_ERR_INVAL;
    }
    if (offset >= file_size(f) || len == 0) {
        return 0;
    }
    u64 avail = f->size - offset;
    if (len > avail) {
        len = avail;
    }
    if (f->backend == FILE_RAM) {
        if (copy_to_user(cr3, user, f->data + offset, len) != 0) {
            return -TWEAK_ERR_FAULT;
        }
        return (i64)len;
    }
    /* Volume file: validate the whole destination first so a bad buffer
     * fails before any device I/O, then stream through the bounce buffer. */
    if (user_span_ok(user, len) != 0 || arch_user_accessible(cr3, user, len, 1) != 0) {
        return -TWEAK_ERR_FAULT;
    }
    u64 done = 0;
    u64 cap = 0;
    u8 *bb = bounce(&cap);
    while (done < len) {
        u64 n = len - done < cap ? len - done : cap;
        i64 got = file_read_kernel(f, offset + done, bb, n);
        if (got < 0) {
            return got;
        }
        if (got == 0) {
            break;
        }
        if (copy_to_user(cr3, user + done, bb, (u64)got) != 0) {
            return -TWEAK_ERR_FAULT;
        }
        done += (u64)got;
    }
    return (i64)done;
}

/* Writes user memory into [offset, offset+len), growing the file up to its
 * capacity (a sparse gap before offset reads back as the zero it was
 * allocated with). Returns the number of bytes written. */
i64 file_write(KFile *f, u64 cr3, u64 user, u64 len, u64 offset) {
    if (!f) {
        return -TWEAK_ERR_BADH;
    }
    if (f->backend == FILE_TFS) {
        /* One transaction per call: copy the whole span in first (1 MiB
         * at most), so the write is atomic and a bad buffer changes
         * nothing. */
        if (len == 0) {
            return 0;
        }
        if (len > FILE_MAX_BYTES) {
            return -TWEAK_ERR_INVAL;
        }
        Volume *v = volume_get(f->volume);
        u8 *kbuf = kmalloc(len);
        if (!v || !kbuf) {
            kfree(kbuf);
            return v ? -TWEAK_ERR_NOMEM : -TWEAK_ERR_IO;
        }
        if (copy_from_user(cr3, kbuf, user, len) != 0) {
            kfree(kbuf);
            return -TWEAK_ERR_FAULT;
        }
        i64 w = tfs_write(v->tfs, f->ino, offset, kbuf, len);
        kfree(kbuf);
        return w < 0 ? volume_tfs_errno((int)w) : w;
    }
    if (f->backend != FILE_RAM) {
        return -TWEAK_ERR_PERM; /* FAT volumes are mounted read-only */
    }
    if (len == 0) {
        return 0;
    }
    if (len > FILE_MAX_BYTES || offset > f->cap || len > f->cap - offset) {
        return -TWEAK_ERR_NOMEM;
    }
    if (copy_from_user(cr3, f->data + offset, user, len) != 0) {
        return -TWEAK_ERR_FAULT;
    }
    if (offset + len > f->size) {
        f->size = offset + len;
    }
    return (i64)len;
}

void file_info(KFile *f, u64 *size, u64 *cap) {
    *size = file_size(f);
    *cap = f->cap;
}

u32 file_live_count(void) {
    u32 n = 0;
    for (int i = 0; i < FILE_CAP; i++) {
        n += g_file[i].obj.refs != 0;
    }
    return n;
}

/* ---------------------------------------------------------- completion */

static void completion_destroy(KObject *o) {
    if (o->wait_head) {
        panic("completion queue destroyed with waiters");
    }
    tweak_memset(o, 0, sizeof(KCompletion));
}

/* Level-triggered and non-consuming for the generic wait layer, exactly like
 * a port: a generic wait observes readiness; COMPLETION_GET dequeues. */
static int completion_signaled(const KObject *o, const struct Thread *t) {
    (void)t;
    return ((const KCompletion *)o)->count != 0;
}

static const KObjectOps g_completion_ops = {completion_destroy, completion_signaled, 0};

KCompletion *completion_create(int *err) {
    *err = -TWEAK_ERR_NOMEM;
    for (int i = 0; i < COMPLETION_CAP; i++) {
        KCompletion *c = &g_completion[i];
        if (c->obj.refs == 0) {
            tweak_memset(c, 0, sizeof(*c));
            kobj_init(&c->obj, KOBJ_COMPLETION, &g_completion_ops, KOBJ_REF_MAX);
            *err = 0;
            return c;
        }
    }
    return 0;
}

int completion_post(KCompletion *c, u64 key, i64 status, u64 info) {
    if (!c || c->count >= COMPLETION_Q) {
        return -1;
    }
    u32 slot = (c->head + c->count) % COMPLETION_Q;
    c->q[slot].key = key;
    c->q[slot].status = status;
    c->q[slot].info = info;
    c->q[slot].reserved = 0;
    c->count++;
    kobj_signal(&c->obj);
    return 0;
}

int completion_dequeue(KCompletion *c, IoCompletion *out) {
    if (!c || c->count == 0) {
        return -1;
    }
    *out = c->q[c->head];
    c->head = (c->head + 1) % COMPLETION_Q;
    c->count--;
    return 0;
}

u32 completion_live_count(void) {
    u32 n = 0;
    for (int i = 0; i < COMPLETION_CAP; i++) {
        n += g_completion[i].obj.refs != 0;
    }
    return n;
}

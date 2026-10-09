#include "tweak/io.h"
#include "tweak/heap.h"
#include "tweak/panic.h"
#include "tweak/string.h"
#include "tweak/syscall.h"
#include "tweak/usercopy.h"
#include "tweak/userva.h"

/* See include/tweak/io.h for the model. Files and completion queues live in
 * bounded static pools, like events and semaphores. */

static KFile g_file[FILE_CAP];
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
    *err = 0;
    return f;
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
    if (offset >= f->size || len == 0) {
        return 0;
    }
    u64 avail = f->size - offset;
    if (len > avail) {
        len = avail;
    }
    if (copy_to_user(cr3, user, f->data + offset, len) != 0) {
        return -TWEAK_ERR_FAULT;
    }
    return (i64)len;
}

/* Writes user memory into [offset, offset+len), growing the file up to its
 * capacity (a sparse gap before offset reads back as the zero it was
 * allocated with). Returns the number of bytes written. */
i64 file_write(KFile *f, u64 cr3, u64 user, u64 len, u64 offset) {
    if (!f) {
        return -TWEAK_ERR_BADH;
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

void file_info(const KFile *f, u64 *size, u64 *cap) {
    *size = f->size;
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

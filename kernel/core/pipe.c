#include "tweak/pipe.h"

#include "tweak/heap.h"
#include "tweak/string.h"
#include "tweak/syscall.h"
#include "tweak/usercopy.h"

static KPipe g_pipe[PIPE_CAP];

static void end_destroy(KObject *o) {
    KPipeEnd *e = (KPipeEnd *)o;
    KPipe *p = e->pipe;
    p->open[e->write] = 0;
    if (p->open[!e->write]) {
        /* The other side sees EOF (reader) or a broken pipe (writer). */
        kobj_signal(&p->end[!e->write].obj);
        return;
    }
    kfree(p->buf);
    tweak_memset(p, 0, sizeof(*p));
}

static int end_signaled(const KObject *o, const struct Thread *t) {
    (void)t;
    const KPipeEnd *e = (const KPipeEnd *)o;
    const KPipe *p = e->pipe;
    if (e->write) {
        return p->count < p->cap || !p->open[0];
    }
    return p->count > 0 || !p->open[1];
}

static const KObjectOps g_end_ops = {end_destroy, end_signaled, 0};

int pipe_create(KPipeEnd **rd, KPipeEnd **wr) {
    KPipe *p = 0;
    for (int i = 0; i < PIPE_CAP && !p; i++) {
        if (!g_pipe[i].used) {
            p = &g_pipe[i];
        }
    }
    if (!p) {
        return -TWEAK_ERR_NOMEM;
    }
    u8 *buf = kmalloc(TWEAK_PIPE_BYTES);
    if (!buf) {
        return -TWEAK_ERR_NOMEM;
    }
    tweak_memset(p, 0, sizeof(*p));
    p->used = 1;
    p->buf = buf;
    p->cap = TWEAK_PIPE_BYTES;
    for (int i = 0; i < 2; i++) {
        kobj_init(&p->end[i].obj, KOBJ_PIPE, &g_end_ops, KOBJ_REF_MAX);
        p->end[i].pipe = p;
        p->end[i].write = (u8)i;
        p->open[i] = 1;
    }
    *rd = &p->end[0];
    *wr = &p->end[1];
    return 0;
}

i64 pipe_read(KPipeEnd *e, u64 cr3, u64 user, u64 len) {
    KPipe *p = e->pipe;
    if (e->write || len == 0) {
        return e->write ? -TWEAK_ERR_PERM : 0;
    }
    if (p->count == 0) {
        return p->open[1] ? -TWEAK_ERR_AGAIN : 0;
    }
    u64 n = len < p->count ? len : p->count;
    u32 first = p->cap - p->head;
    u64 a = n < first ? n : first;
    if (copy_to_user(cr3, user, p->buf + p->head, a) != 0 ||
        (n > a && copy_to_user(cr3, user + a, p->buf, n - a) != 0)) {
        return -TWEAK_ERR_FAULT;
    }
    p->head = (u32)((p->head + n) % p->cap);
    p->count -= (u32)n;
    if (p->open[1]) {
        kobj_signal(&p->end[1].obj); /* space for a waiting writer */
    }
    return (i64)n;
}

i64 pipe_write(KPipeEnd *e, u64 cr3, u64 user, u64 len) {
    KPipe *p = e->pipe;
    if (!e->write) {
        return -TWEAK_ERR_PERM;
    }
    if (!p->open[0]) {
        return -TWEAK_ERR_STATE;
    }
    if (len == 0) {
        return 0;
    }
    u32 room = p->cap - p->count;
    if (room == 0) {
        return -TWEAK_ERR_AGAIN;
    }
    u64 n = len < room ? len : room;
    u32 tail = (p->head + p->count) % p->cap;
    u32 first = p->cap - tail;
    u64 a = n < first ? n : first;
    if (copy_from_user(cr3, p->buf + tail, user, a) != 0 ||
        (n > a && copy_from_user(cr3, p->buf, user + a, n - a) != 0)) {
        return -TWEAK_ERR_FAULT;
    }
    p->count += (u32)n;
    kobj_signal(&p->end[0].obj);
    return (i64)n;
}

u32 pipe_live_count(void) {
    u32 n = 0;
    for (int i = 0; i < PIPE_CAP; i++) {
        n += g_pipe[i].used;
    }
    return n;
}

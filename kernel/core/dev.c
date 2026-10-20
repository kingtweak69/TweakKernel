#include "tweak/dev.h"
#include "tweak/heap.h"
#include "tweak/string.h"
#include "tweak/syscall.h"

#include "kernel/core/fbcon.h"

/* See include/tweak/dev.h for the model. */

/* ---------------------------------------------------------- framebuffer */

static KFbDev g_fb;

static void fb_destroy(KObject *o) {
    (void)o;
    g_fb.mapped = 0;
    /* The program's pixels are still on the screen: wipe them and give the
     * display back to the kernel console. */
    fbcon_suspend(0);
}

static const KObjectOps g_fb_ops = {fb_destroy, 0, 0};

void fbdev_init(const FbInfo *fb) {
    tweak_memset(&g_fb, 0, sizeof(g_fb));
    if (fb && fb->base && fb->size && fb->width && fb->height && fb->pixels_per_scanline >= fb->width &&
        (fb->format == TWEAK_FB_RGB || fb->format == TWEAK_FB_BGR)) {
        g_fb.info = *fb;
        g_fb.present = 1;
    }
}

KFbDev *fbdev_acquire(int *err) {
    if (!g_fb.present || g_fb.obj.refs != 0) {
        *err = -TWEAK_ERR_STATE;
        return 0;
    }
    kobj_init(&g_fb.obj, KOBJ_FB, &g_fb_ops, 8);
    g_fb.mapped = 0;
    fbcon_suspend(1);
    *err = 0;
    return &g_fb;
}

KFbDev *fbdev_get(void) {
    return &g_fb;
}

int fbdev_owned(void) {
    return g_fb.obj.refs != 0;
}

/* ------------------------------------------------------------- keyboard */

static KInput g_input;
static u8 g_ring[INPUT_RING];
static volatile u32 g_rhead;
static volatile u32 g_rused;
static volatile u32 g_dropped;

static int input_signaled(const KObject *o, const struct Thread *t) {
    (void)o;
    (void)t;
    return g_rused != 0;
}

static void input_destroy(KObject *o) {
    (void)o;
}

static const KObjectOps g_input_ops = {input_destroy, input_signaled, 0};

KInput *input_open(int *err) {
    if (g_input.obj.refs != 0) {
        *err = -TWEAK_ERR_STATE;
        return 0;
    }
    kobj_init(&g_input.obj, KOBJ_INPUT, &g_input_ops, 8);
    /* Keys typed before anyone listened belong to nobody. */
    g_rhead = 0;
    g_rused = 0;
    g_dropped = 0;
    *err = 0;
    return &g_input;
}

void input_push(u8 code) {
    if (g_input.obj.refs == 0) {
        return;
    }
    if (g_rused >= INPUT_RING) {
        g_dropped++;
        return;
    }
    g_ring[(g_rhead + g_rused) % INPUT_RING] = code;
    g_rused++;
    kobj_signal(&g_input.obj);
}

u32 input_peek(u8 *buf, u32 len) {
    u32 n = 0;
    while (n < len && n < g_rused) {
        buf[n] = g_ring[(g_rhead + n) % INPUT_RING];
        n++;
    }
    return n;
}

void input_drop(u32 n) {
    if (n > g_rused) {
        n = g_rused;
    }
    g_rhead = (g_rhead + n) % INPUT_RING;
    g_rused -= n;
}

u32 input_take(u8 *buf, u32 len) {
    u32 n = input_peek(buf, len);
    input_drop(n);
    return n;
}

u32 input_pending(void) {
    return g_rused;
}

u32 input_dropped(void) {
    return g_dropped;
}

int input_owned(void) {
    return g_input.obj.refs != 0;
}

/* ----------------------------------------------------- terminal channel */

static u32 g_terms;

static KTerm *core_of(const KTermEnd *e) {
    return e->core;
}

static u32 ring_space(const KTermRing *r) {
    return r->cap - r->used;
}

static u32 ring_put(KTermRing *r, const u8 *src, u32 len) {
    u32 n = 0;
    while (n < len && r->used < r->cap) {
        r->buf[(r->head + r->used) % r->cap] = src[n++];
        r->used++;
    }
    return n;
}

static u32 ring_peek(const KTermRing *r, u8 *dst, u32 len) {
    u32 n = 0;
    while (n < len && n < r->used) {
        dst[n] = r->buf[(r->head + n) % r->cap];
        n++;
    }
    return n;
}

static void ring_drop(KTermRing *r, u32 n) {
    if (n > r->used) {
        n = r->used;
    }
    /* Delivered bytes may be a password typed into a hidden prompt: don't
     * leave them lying in kernel memory. */
    for (u32 i = 0; i < n; i++) {
        r->buf[(r->head + i) % r->cap] = 0;
    }
    r->head = (r->head + n) % r->cap;
    r->used -= n;
}

/* The ring an end reads from, and the one it writes into. */
static KTermRing *rd_ring(KTerm *c, u8 side) {
    return side == TERM_HOST ? &c->out : &c->in;
}

static KTermRing *wr_ring(KTerm *c, u8 side) {
    return side == TERM_HOST ? &c->in : &c->out;
}

static int term_signaled(const KObject *o, const struct Thread *t) {
    (void)t;
    const KTermEnd *e = (const KTermEnd *)o;
    KTerm *c = core_of(e);
    u8 peer = (u8)(e->side ^ 1);
    if (rd_ring(c, e->side)->used || !c->end[peer].open) {
        return 1;
    }
    if (e->want_write && ring_space(wr_ring(c, e->side))) {
        return 1;
    }
    if (e->side == TERM_CLIENT && (c->events || c->eof)) {
        return 1;
    }
    return 0;
}

static void term_free(KTerm *c) {
    kfree(c->in.buf);
    kfree(c->out.buf);
    kfree(c);
    g_terms--;
}

static void term_destroy(KObject *o) {
    KTermEnd *e = (KTermEnd *)o;
    KTerm *c = core_of(e);
    e->open = 0;
    KTermEnd *peer = &c->end[e->side ^ 1];
    if (peer->open) {
        /* The peer sees the hang-up as a readable condition. */
        kobj_signal(&peer->obj);
        return;
    }
    term_free(c);
}

static const KObjectOps g_term_ops = {term_destroy, term_signaled, 0};

KTerm *term_create(int *err) {
    *err = -TWEAK_ERR_NOMEM;
    if (g_terms >= TERM_CAP) {
        return 0;
    }
    KTerm *c = kmalloc(sizeof(*c));
    if (!c) {
        return 0;
    }
    tweak_memset(c, 0, sizeof(*c));
    c->in.buf = kmalloc(TERM_IN_BYTES);
    c->out.buf = kmalloc(TERM_OUT_BYTES);
    if (!c->in.buf || !c->out.buf) {
        kfree(c->in.buf);
        kfree(c->out.buf);
        kfree(c);
        return 0;
    }
    c->in.cap = TERM_IN_BYTES;
    c->out.cap = TERM_OUT_BYTES;
    c->cols = 80;
    c->rows = 25;
    for (u8 s = 0; s < 2; s++) {
        kobj_init(&c->end[s].obj, KOBJ_TERM, &g_term_ops, KOBJ_REF_MAX);
        c->end[s].core = c;
        c->end[s].side = s;
        c->end[s].open = 1;
    }
    g_terms++;
    *err = 0;
    return c;
}

KTermEnd *term_end_of(KObject *o) {
    return (o && o->type == KOBJ_TERM) ? (KTermEnd *)o : 0;
}

i64 term_peek(KTermEnd *e, u8 *buf, u32 len) {
    KTerm *c = core_of(e);
    KTermRing *r = rd_ring(c, e->side);
    if (len == 0) {
        return 0;
    }
    if (r->used == 0) {
        if (e->side == TERM_CLIENT && c->eof) {
            return 0;
        }
        return c->end[e->side ^ 1].open ? -TWEAK_ERR_AGAIN : -TWEAK_ERR_STATE;
    }
    return ring_peek(r, buf, len);
}

void term_consume(KTermEnd *e, u32 n) {
    KTerm *c = core_of(e);
    KTermRing *r = rd_ring(c, e->side);
    KTermEnd *peer = &c->end[e->side ^ 1];
    if (r->used == 0) {
        /* The read that reported EOF used it up. */
        if (e->side == TERM_CLIENT) {
            c->eof = 0;
        }
        return;
    }
    ring_drop(r, n);
    /* A writer that hit a full ring stays signaled (level-triggered) until
     * its next write succeeds. */
    if (peer->open && peer->want_write && n) {
        kobj_signal(&peer->obj);
    }
}

i64 term_read(KTermEnd *e, u8 *buf, u32 len) {
    i64 n = term_peek(e, buf, len);
    if (n >= 0 && len) {
        term_consume(e, (u32)n);
    }
    return n;
}

i64 term_write(KTermEnd *e, const u8 *buf, u32 len) {
    KTerm *c = core_of(e);
    KTermEnd *peer = &c->end[e->side ^ 1];
    if (!peer->open) {
        return -TWEAK_ERR_STATE;
    }
    if (len == 0) {
        return 0;
    }
    KTermRing *r = wr_ring(c, e->side);
    u32 n = ring_put(r, buf, len);
    if (n == 0) {
        e->want_write = 1;
        return -TWEAK_ERR_AGAIN;
    }
    e->want_write = 0;
    kobj_signal(&peer->obj);
    return (i64)n;
}

i64 term_control(KTermEnd *e, u64 op, u64 arg) {
    KTerm *c = core_of(e);
    KTermEnd *client = &c->end[TERM_CLIENT];
    if (e->side == TERM_HOST) {
        switch (op) {
        case TWEAK_TERM_INTERRUPT:
            /* Typed-ahead input is discarded, as a TTY does on ^C. */
            ring_drop(&c->in, c->in.used);
            c->events |= TWEAK_TERM_EV_INTERRUPT;
            break;
        case TWEAK_TERM_SUSPEND:
            c->events |= TWEAK_TERM_EV_SUSPEND;
            break;
        case TWEAK_TERM_EOF:
            c->eof = 1;
            break;
        case TWEAK_TERM_RESIZE: {
            u64 cols = arg & 0xFFFF;
            u64 rows = (arg >> 16) & 0xFFFF;
            if (cols == 0 || rows == 0 || (arg >> 32) != 0) {
                return -TWEAK_ERR_INVAL;
            }
            c->cols = (u16)cols;
            c->rows = (u16)rows;
            c->events |= TWEAK_TERM_EV_RESIZE;
            break;
        }
        case TWEAK_TERM_SET_MODE:
        case TWEAK_TERM_TAKE_EVENTS:
            return -TWEAK_ERR_PERM;
        default:
            return -TWEAK_ERR_INVAL;
        }
        if (client->open) {
            kobj_signal(&client->obj);
        }
        return 0;
    }
    switch (op) {
    case TWEAK_TERM_SET_MODE:
        if (arg & ~(u64)TWEAK_TERM_MODE_MASK) {
            return -TWEAK_ERR_INVAL;
        }
        c->mode = (u32)arg;
        return 0;
    case TWEAK_TERM_TAKE_EVENTS: {
        u32 ev = c->events;
        c->events = 0;
        return ev;
    }
    case TWEAK_TERM_INTERRUPT:
    case TWEAK_TERM_SUSPEND:
    case TWEAK_TERM_EOF:
    case TWEAK_TERM_RESIZE:
        return -TWEAK_ERR_PERM;
    default:
        return -TWEAK_ERR_INVAL;
    }
}

void term_query(const KTermEnd *e, void *info32) {
    TweakTermInfo *info = info32;
    const KTerm *c = e->core;
    tweak_memset(info, 0, sizeof(*info));
    info->cols = c->cols;
    info->rows = c->rows;
    info->mode = c->mode;
    info->events = c->events;
    info->in_used = c->in.used;
    info->out_used = c->out.used;
    info->peer_open = c->end[e->side ^ 1].open;
    info->side = e->side;
}

u32 term_live_count(void) {
    return g_terms;
}

#include "tweak/heap.h"
#include "tweak/kobject.h"
#include "tweak/kproc.h"
#include "tweak/panic.h"
#include "tweak/string.h"

void kobj_wait_link(KObject *o, WaitBlock *b) {
    if (o == 0 || b == 0 || b->linked) {
        panic("wait block link invariant");
    }
    b->obj = o;
    b->next = 0;
    b->linked = 1;
    if (o->wait_tail) {
        o->wait_tail->next = b;
    } else {
        o->wait_head = b;
    }
    o->wait_tail = b;
}

void kobj_wait_unlink(KObject *o, WaitBlock *b) {
    if (o == 0 || b == 0 || !b->linked) {
        return;
    }
    WaitBlock *prev = 0;
    for (WaitBlock *cur = o->wait_head; cur; prev = cur, cur = cur->next) {
        if (cur != b) {
            continue;
        }
        if (prev) {
            prev->next = cur->next;
        } else {
            o->wait_head = cur->next;
        }
        if (o->wait_tail == cur) {
            o->wait_tail = prev;
        }
        b->next = 0;
        b->linked = 0;
        return;
    }
    panic("wait block not on its object queue");
}

void kobj_signal(KObject *o) {
    if (o == 0 || atomic_load_u32(&o->refs) == 0) {
        return;
    }
    /* Completion actions may drop other references; pin across the loop. */
    atomic_inc_u32(&o->refs);
    /* A completed waiter unlinks all of its blocks (possibly several on this
     * object, possibly the scan cursor's successor), so rescan from the head
     * after every completion. Each completion removes at least one block, so
     * this terminates; skipped wait-all waiters stay skipped because neither
     * completion nor consumption makes an object more signaled. */
    for (;;) {
        WaitBlock *b = o->wait_head;
        while (b && !(kobj_signaled_for(o, b->thread) && kwait_offer(b->thread, b))) {
            b = b->next;
        }
        if (!b) {
            break;
        }
    }
    kobj_unref(o);
}

void *kpool_take(KPool *p, u32 type, const KObjectOps *ops) {
    for (u32 i = p->from; i < p->cap; i++) {
        u8 **chunk = &p->chunk[i / p->per];
        if (*chunk == 0) {
            *chunk = kmalloc((u64)p->per * p->size);
            if (*chunk == 0) {
                return 0;
            }
            tweak_memset(*chunk, 0, (u64)p->per * p->size);
        }
        KObject *o = (KObject *)(void *)(*chunk + (u64)(i % p->per) * p->size);
        if (o->refs != 0) {
            continue;
        }
        p->from = i + 1;
        p->live++;
        tweak_memset(o, 0, p->size);
        kobj_init(o, type, ops, KOBJ_REF_MAX);
        o->pool_slot = (u16)i;
        return o;
    }
    return 0;
}

void kpool_give(KPool *p, void *obj) {
    u32 i = ((KObject *)obj)->pool_slot;
    tweak_memset(obj, 0, p->size);
    p->live--;
    if (i < p->from) {
        p->from = i;
    }
}

static KPool g_events = {.size = sizeof(KEvent), .per = EVENT_CAP / KPOOL_CHUNKS, .cap = EVENT_CAP};
static KPool g_sems = {.size = sizeof(KSemaphore), .per = SEMAPHORE_CAP / KPOOL_CHUNKS, .cap = SEMAPHORE_CAP};

static void event_destroy(KObject *o) {
    if (o->wait_head) {
        panic("event destroyed with waiters");
    }
    namespace_forget(o);
    kpool_give(&g_events, o);
}

static int event_signaled(const KObject *o, const Thread *t) {
    (void)t;
    return ((const KEvent *)o)->state != 0;
}

static int event_consume(KObject *o, Thread *t) {
    (void)t;
    KEvent *e = (KEvent *)o;
    if (!e->manual) {
        e->state = 0;
    }
    return 0;
}

static const KObjectOps g_event_ops = {event_destroy, event_signaled, event_consume};

KEvent *event_create(int manual, int initial) {
    KEvent *e = kpool_take(&g_events, KOBJ_EVENT, &g_event_ops);
    if (e == 0) {
        return 0;
    }
    e->manual = manual ? 1 : 0;
    e->state = initial ? 1 : 0;
    return e;
}

int event_set(KEvent *e) {
    int prev = e->state;
    e->state = 1;
    kobj_signal(&e->obj);
    return prev;
}

int event_reset(KEvent *e) {
    int prev = e->state;
    e->state = 0;
    return prev;
}

static void sem_destroy(KObject *o) {
    if (o->wait_head) {
        panic("semaphore destroyed with waiters");
    }
    namespace_forget(o);
    kpool_give(&g_sems, o);
}

static int sem_signaled(const KObject *o, const Thread *t) {
    (void)t;
    return ((const KSemaphore *)o)->count != 0;
}

static int sem_consume(KObject *o, Thread *t) {
    (void)t;
    KSemaphore *s = (KSemaphore *)o;
    if (s->count == 0) {
        panic("semaphore consumed at zero");
    }
    s->count--;
    return 0;
}

static const KObjectOps g_sem_ops = {sem_destroy, sem_signaled, sem_consume};

KSemaphore *semaphore_create(u32 initial, u32 max) {
    if (max == 0 || initial > max) {
        return 0;
    }
    KSemaphore *s = kpool_take(&g_sems, KOBJ_SEMAPHORE, &g_sem_ops);
    if (s == 0) {
        return 0;
    }
    s->count = initial;
    s->max = max;
    return s;
}

int semaphore_release(KSemaphore *s, u32 count, u32 *prev) {
    if (s == 0 || count == 0 || count > s->max - s->count) {
        return -1;
    }
    if (prev) {
        *prev = s->count;
    }
    s->count += count;
    kobj_signal(&s->obj);
    return 0;
}

u32 sync_live_events(void) {
    return g_events.live;
}

u32 sync_live_semaphores(void) {
    return g_sems.live;
}

/* ----------------------------------------------------------------- mutex */

static KPool g_mutexes = {.size = sizeof(KMutex), .per = MUTEX_CAP / KPOOL_CHUNKS, .cap = MUTEX_CAP};

static void owned_unlink(KMutex *m) {
    Thread *t = m->owner;
    if (!t) {
        return;
    }
    KMutex **pp = &t->owned;
    while (*pp && *pp != m) {
        pp = &(*pp)->next_owned;
    }
    if (*pp != m) {
        panic("owned mutex missing from its owner's list");
    }
    *pp = m->next_owned;
    m->next_owned = 0;
    m->owner = 0;
    m->recursion = 0;
}

static void owned_link(KMutex *m, Thread *t) {
    m->owner = t;
    m->recursion = 1;
    m->next_owned = t->owned;
    t->owned = m;
}

/* Ownership holds no reference: destroying an owned mutex (its last handle
 * closed by the owner) just removes it from the owner's list. */
static void mutex_destroy(KObject *o) {
    if (o->wait_head) {
        panic("mutex destroyed with waiters");
    }
    KMutex *m = (KMutex *)o;
    namespace_forget(o);
    owned_unlink(m);
    kpool_give(&g_mutexes, o);
}

static int mutex_signaled(const KObject *o, const Thread *t) {
    const KMutex *m = (const KMutex *)o;
    if (m->owner == 0) {
        return 1;
    }
    return t != 0 && m->owner == t && m->recursion < MUTEX_RECURSION_MAX;
}

static int mutex_consume(KObject *o, Thread *t) {
    KMutex *m = (KMutex *)o;
    if (!t || !mutex_signaled(o, t)) {
        panic("mutex consumed while not signaled for the acquirer");
    }
    if (m->owner == t) {
        m->recursion++;
        return 0;
    }
    owned_link(m, t);
    int abandoned = m->abandoned;
    m->abandoned = 0;
    return abandoned;
}

static const KObjectOps g_mutex_ops = {mutex_destroy, mutex_signaled, mutex_consume};

KMutex *mutex_create(Thread *initial_owner) {
    KMutex *m = kpool_take(&g_mutexes, KOBJ_MUTEX, &g_mutex_ops);
    if (m == 0) {
        return 0;
    }
    if (initial_owner) {
        owned_link(m, initial_owner);
    }
    return m;
}

int mutex_release(KMutex *m, Thread *t, u32 *prev) {
    if (!m || !t || m->owner != t) {
        return -1;
    }
    if (prev) {
        *prev = m->recursion;
    }
    if (--m->recursion == 0) {
        owned_unlink(m);
        kobj_signal(&m->obj);
    }
    return 0;
}

void mutex_abandon_all(Thread *t) {
    while (t->owned) {
        KMutex *m = t->owned;
        owned_unlink(m);
        m->abandoned = 1;
        kobj_signal(&m->obj);
    }
}

int mutex_at_limit(const KObject *o, const Thread *t) {
    if (!o || o->type != KOBJ_MUTEX) {
        return 0;
    }
    const KMutex *m = (const KMutex *)o;
    return m->owner == t && m->recursion >= MUTEX_RECURSION_MAX;
}

u32 sync_live_mutexes(void) {
    return g_mutexes.live;
}

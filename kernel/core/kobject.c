#include "tweak/kobject.h"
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
    if (o == 0 || o->refs == 0) {
        return;
    }
    /* Completion actions may drop other references; pin across the loop. */
    o->refs++;
    while (o->wait_head && kobj_signaled(o)) {
        WaitBlock *b = o->wait_head;
        kobj_consume(o);
        kwait_satisfied(b->thread, b);
        if (o->wait_head == b) {
            panic("satisfied wait left its block queued");
        }
    }
    kobj_unref(o);
}

/* Events and semaphores live in bounded static pools. */
static KEvent g_event[EVENT_CAP];
static KSemaphore g_sem[SEMAPHORE_CAP];

static void event_destroy(KObject *o) {
    if (o->wait_head) {
        panic("event destroyed with waiters");
    }
    tweak_memset(o, 0, sizeof(KEvent));
}

static int event_signaled(const KObject *o) {
    return ((const KEvent *)o)->state != 0;
}

static void event_consume(KObject *o) {
    KEvent *e = (KEvent *)o;
    if (!e->manual) {
        e->state = 0;
    }
}

static const KObjectOps g_event_ops = {event_destroy, event_signaled, event_consume};

KEvent *event_create(int manual, int initial) {
    for (int i = 0; i < EVENT_CAP; i++) {
        KEvent *e = &g_event[i];
        if (e->obj.refs != 0) {
            continue;
        }
        tweak_memset(e, 0, sizeof(*e));
        kobj_init(&e->obj, KOBJ_EVENT, &g_event_ops, KOBJ_REF_MAX);
        e->manual = manual ? 1 : 0;
        e->state = initial ? 1 : 0;
        return e;
    }
    return 0;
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
    tweak_memset(o, 0, sizeof(KSemaphore));
}

static int sem_signaled(const KObject *o) {
    return ((const KSemaphore *)o)->count != 0;
}

static void sem_consume(KObject *o) {
    KSemaphore *s = (KSemaphore *)o;
    if (s->count == 0) {
        panic("semaphore consumed at zero");
    }
    s->count--;
}

static const KObjectOps g_sem_ops = {sem_destroy, sem_signaled, sem_consume};

KSemaphore *semaphore_create(u32 initial, u32 max) {
    if (max == 0 || initial > max) {
        return 0;
    }
    for (int i = 0; i < SEMAPHORE_CAP; i++) {
        KSemaphore *s = &g_sem[i];
        if (s->obj.refs != 0) {
            continue;
        }
        tweak_memset(s, 0, sizeof(*s));
        kobj_init(&s->obj, KOBJ_SEMAPHORE, &g_sem_ops, KOBJ_REF_MAX);
        s->count = initial;
        s->max = max;
        return s;
    }
    return 0;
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
    u32 n = 0;
    for (int i = 0; i < EVENT_CAP; i++) {
        n += g_event[i].obj.refs != 0;
    }
    return n;
}

u32 sync_live_semaphores(void) {
    u32 n = 0;
    for (int i = 0; i < SEMAPHORE_CAP; i++) {
        n += g_sem[i].obj.refs != 0;
    }
    return n;
}

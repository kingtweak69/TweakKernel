#pragma once

#include "tweak/types.h"

/* Native kernel objects (M4).
 *
 * Every waitable or shareable kernel object starts with a KObject header:
 * a type tag, a bounded reference count, and a FIFO queue of wait blocks.
 * References are owned by handles, by waiting threads, by thread records
 * (a thread record owns its process), and by an object's own "alive" state
 * (for example a running thread). The last unref calls ops->destroy.
 *
 * Signal semantics follow the NT dispatcher model: a wait is satisfied at
 * signal time, in FIFO order, by the signaller. ops->consume runs once per
 * satisfied wait (auto-reset events reset, semaphores decrement). An object
 * with a non-empty wait queue is never left signaled for a consuming type.
 *
 * Concurrency: UP, kernel non-preemptible, called with interrupts masked.
 * SMP needs a per-object (dispatcher) lock held across signaled/consume and
 * queue mutation; destroy must stay outside that lock.
 */

enum {
    KOBJ_NONE = 0,
    KOBJ_PROCESS = 1,
    KOBJ_THREAD = 2,
    KOBJ_PORT = 3,
    KOBJ_EVENT = 4,
    KOBJ_SEMAPHORE = 5,
    KOBJ_SECTION = 6,
    KOBJ_TYPES = 7
};

#define KOBJ_REF_MAX 1024u

struct KObject;
struct Thread;

typedef struct WaitBlock {
    struct Thread *thread;
    struct KObject *obj;
    struct WaitBlock *next;
    u32 index;
    u32 linked;
} WaitBlock;

typedef struct KObjectOps {
    void (*destroy)(struct KObject *obj);
    int (*signaled)(const struct KObject *obj);
    void (*consume)(struct KObject *obj);
} KObjectOps;

typedef struct KObject {
    const KObjectOps *ops;
    u32 type;
    u32 refs;
    u32 ref_max;
    u32 pad;
    WaitBlock *wait_head;
    WaitBlock *wait_tail;
} KObject;

static inline void kobj_init(KObject *o, u32 type, const KObjectOps *ops, u32 ref_max) {
    o->ops = ops;
    o->type = type;
    o->refs = 1;
    o->ref_max = ref_max;
    o->pad = 0;
    o->wait_head = 0;
    o->wait_tail = 0;
}

/* Takes a counted reference. Fails on a dead object or at the type bound. */
static inline int kobj_ref(KObject *o) {
    if (o == 0 || o->refs == 0 || o->refs >= o->ref_max) {
        return -1;
    }
    o->refs++;
    return 0;
}

static inline void kobj_unref(KObject *o) {
    if (o == 0 || o->refs == 0) {
        return;
    }
    o->refs--;
    if (o->refs == 0 && o->ops && o->ops->destroy) {
        o->ops->destroy(o);
    }
}

static inline int kobj_signaled(const KObject *o) {
    return o && o->refs && o->ops && o->ops->signaled && o->ops->signaled(o);
}

static inline void kobj_consume(KObject *o) {
    if (o && o->ops && o->ops->consume) {
        o->ops->consume(o);
    }
}

void kobj_wait_link(KObject *o, WaitBlock *b);
void kobj_wait_unlink(KObject *o, WaitBlock *b);
/* Satisfies waiters FIFO while the object stays signaled. */
void kobj_signal(KObject *o);
/* Thread layer: complete b->thread's wait, satisfied through block b.
 * Must unlink every block of that thread, including b. */
void kwait_satisfied(struct Thread *t, WaitBlock *b);

typedef struct {
    KObject obj;
    u8 manual;
    u8 state;
} KEvent;

typedef struct {
    KObject obj;
    u32 count;
    u32 max;
} KSemaphore;

#define EVENT_CAP 32
#define SEMAPHORE_CAP 16

KEvent *event_create(int manual, int initial);
/* Both return the previous state. */
int event_set(KEvent *e);
int event_reset(KEvent *e);
KSemaphore *semaphore_create(u32 initial, u32 max);
/* 0 and the previous count, or -1 when count would exceed max (no change). */
int semaphore_release(KSemaphore *s, u32 count, u32 *prev);
u32 sync_live_events(void);
u32 sync_live_semaphores(void);

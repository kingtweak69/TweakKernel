#pragma once

#include "tweak/spinlock.h"
#include "tweak/types.h"

/* Native kernel objects (M4, extended in M5).
 *
 * Every waitable or shareable kernel object starts with a KObject header:
 * a type tag, a bounded reference count, and a FIFO queue of wait blocks.
 * References are owned by handles, by waiting threads, by thread records
 * (a thread record owns its process), and by an object's own "alive" state
 * (for example a running thread). The last unref calls ops->destroy.
 *
 * Signal semantics follow the NT dispatcher model: a wait is satisfied at
 * signal time by the signaller. kobj_signal scans the queue in FIFO order
 * and offers the object to each waiter; the thread layer decides whether
 * that waiter can complete (a wait-any can, a wait-all only when every one
 * of its objects is signaled for it) and then consumes atomically. A
 * waiter that cannot complete is skipped, not a barrier, so a pending
 * wait-all never starves wait-any waiters queued behind it.
 *
 * "Signaled" may depend on the waiting thread: a mutex owned by T is
 * signaled for T (recursive acquire) and not for anyone else. ops->signaled
 * and ops->consume therefore take the waiting thread (0 = no particular
 * thread). consume returns 1 when the acquisition reports abandonment.
 *
 * Concurrency: UP, kernel non-preemptible, called with interrupts masked.
 * SMP: the dispatcher lock (LOCK_DISPATCH, see ARCHITECTURE.md) must be held
 * across signaled/consume and every queue mutation, and for the whole
 * evaluation of a wait-all; destroy runs outside it.
 */

enum {
    KOBJ_NONE = 0,
    KOBJ_PROCESS = 1,
    KOBJ_THREAD = 2,
    KOBJ_PORT = 3,
    KOBJ_EVENT = 4,
    KOBJ_SEMAPHORE = 5,
    KOBJ_SECTION = 6,
    KOBJ_MUTEX = 7,
    KOBJ_FILE = 8,
    KOBJ_COMPLETION = 9,
    KOBJ_DIRECTORY = 10,
    KOBJ_PIPE = 11,
    KOBJ_INPUT = 12,
    KOBJ_TYPES = 13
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
    int (*signaled)(const struct KObject *obj, const struct Thread *t);
    int (*consume)(struct KObject *obj, struct Thread *t);
} KObjectOps;

typedef struct KObject {
    const KObjectOps *ops;
    u32 type;
    u32 refs;
    u32 ref_max;
    u16 name_slot; /* 1-based namespace entry, 0 = unnamed (weak back-link) */
    u16 pool_slot; /* where in its KPool */
    WaitBlock *wait_head;
    WaitBlock *wait_tail;
} KObject;

static inline void kobj_init(KObject *o, u32 type, const KObjectOps *ops, u32 ref_max) {
    o->ops = ops;
    o->type = type;
    o->refs = 1;
    o->ref_max = ref_max;
    o->name_slot = 0;
    o->pool_slot = 0;
    o->wait_head = 0;
    o->wait_tail = 0;
}

/* Takes a counted reference. Fails on a dead object or at the type bound.
 * The refcount is the one KObject field genuinely shared across processes
 * (a handle or a wait in another address space holds a reference), so it is
 * maintained with atomic read-modify-write: a bounded CAS loop here and an
 * atomic decrement in unref keep it correct without a lock once there are
 * multiple CPUs. On UP these lower to ordinary ops. (The wait queue, state
 * and type still need the dispatcher lock under SMP; see ARCHITECTURE.md.) */
static inline int kobj_ref(KObject *o) {
    if (o == 0) {
        return -1;
    }
    u32 cur = atomic_load_u32(&o->refs);
    for (;;) {
        if (cur == 0 || cur >= o->ref_max) {
            return -1;
        }
        if (atomic_cas_u32(&o->refs, &cur, cur + 1)) {
            return 0;
        }
    }
}

static inline void kobj_unref(KObject *o) {
    if (o == 0 || atomic_load_u32(&o->refs) == 0) {
        return;
    }
    if (atomic_dec_u32(&o->refs) == 0 && o->ops && o->ops->destroy) {
        o->ops->destroy(o);
    }
}

static inline int kobj_signaled_for(const KObject *o, const struct Thread *t) {
    return o && atomic_load_u32(&o->refs) && o->ops && o->ops->signaled && o->ops->signaled(o, t);
}

static inline int kobj_signaled(const KObject *o) {
    return kobj_signaled_for(o, 0);
}

/* Returns 1 when the satisfied acquisition reports abandonment. */
static inline int kobj_consume(KObject *o, struct Thread *t) {
    if (o && o->ops && o->ops->consume) {
        return o->ops->consume(o, t);
    }
    return 0;
}

void kobj_wait_link(KObject *o, WaitBlock *b);
void kobj_wait_unlink(KObject *o, WaitBlock *b);
/* Offers the object to its waiters in FIFO order until no waiter can complete. */
void kobj_signal(KObject *o);
/* Thread layer: try to complete b->thread's wait through block b. Returns 1
 * (and has unlinked every block of that thread) when the wait completed,
 * 0 when it must keep waiting (a wait-all whose other objects are not all
 * signaled for it). Consumption is all-or-nothing. */
int kwait_offer(struct Thread *t, WaitBlock *b);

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

/* Objects of one kind, cap at most. Their memory comes from the kernel heap,
 * `per` objects at a time, and is kept for reuse: in the kernel's image it
 * would have to find room with the firmware at boot. */
#define KPOOL_CHUNKS 64
typedef struct {
    u32 size, per, cap; /* cap <= KPOOL_CHUNKS * per */
    u32 from;           /* every slot below is in use */
    u32 live;
    u8 *chunk[KPOOL_CHUNKS];
} KPool;
/* A zeroed object (its KObject first, initialized), or 0. */
void *kpool_take(KPool *p, u32 type, const KObjectOps *ops);
void kpool_give(KPool *p, void *obj);

/* System-wide. One browser-based program is seven processes with hundreds
 * of events each while a page loads (these were 1024 and 256). */
#define EVENT_CAP 16384
#define SEMAPHORE_CAP 4096

KEvent *event_create(int manual, int initial);
/* Both return the previous state. */
int event_set(KEvent *e);
int event_reset(KEvent *e);
KSemaphore *semaphore_create(u32 initial, u32 max);
/* 0 and the previous count, or -1 when count would exceed max (no change). */
int semaphore_release(KSemaphore *s, u32 count, u32 *prev);
u32 sync_live_events(void);
u32 sync_live_semaphores(void);

/* Mutex (M5): NT mutant semantics. Owned by one thread with a recursion
 * count; signaled when unowned (or, for its owner, always). Only the owner
 * can release. A thread that terminates while owning a mutex abandons it:
 * ownership is cleared and the next acquirer is told (WAIT_ABANDONED). */
#define MUTEX_CAP 2048 /* was 256 */
#define MUTEX_RECURSION_MAX 0xFFFFu
typedef struct KMutex {
    KObject obj;
    struct Thread *owner;
    struct KMutex *next_owned; /* owner's list */
    u32 recursion;
    u8 abandoned;
} KMutex;

KMutex *mutex_create(struct Thread *initial_owner);
/* 0 and the previous recursion count, -1 if t is not the owner. */
int mutex_release(KMutex *m, struct Thread *t, u32 *prev);
/* Abandons every mutex owned by t (thread termination). */
void mutex_abandon_all(struct Thread *t);
/* 1 when t owns m at the recursion ceiling (a further acquire must fail). */
int mutex_at_limit(const KObject *o, const struct Thread *t);
u32 sync_live_mutexes(void);

/* Named object namespace (M5). A single global, flat, case-sensitive table.
 * Names are 1..NAME_MAX-1 bytes of printable ASCII (0x21..0x7E), so '\' is a
 * legal name byte but the namespace is flat (no directory walk): TweakWin
 * prefixes names itself. A name is a WEAK link: it holds no reference, and
 * namespace_forget runs from an object's destroy so the entry disappears
 * exactly when the object does. Lookups are therefore never stale and an id
 * can never be resurrected. */
#define NAMESPACE_CAP 2048 /* inherited sections, mapped files, named events (was 1536) */
#define NAME_MAX 64
/* Registers o under name (NUL-terminated, already validated) if free. 0 and
 * the slot, -1 on a full table. */
int namespace_insert(KObject *o, const char *name);
/* Live object of exactly `type` registered under name, with a new reference
 * taken, or 0 (absent, wrong type, or ref ceiling). */
KObject *namespace_lookup(const char *name, u32 type);
/* KObject type registered under name, or KOBJ_NONE. Takes no reference. */
u32 namespace_type_at(const char *name);
/* Removes o's entry if it has one. Called from destroy. */
void namespace_forget(KObject *o);
int namespace_name_ok(const char *name, u64 len);
u32 namespace_live(void);

#include "tweak/accept.h"
#include "tweak/arch.h"
#include "tweak/clock.h"
#include "tweak/console.h"
#include "tweak/pcidev.h"
#include "tweak/kproc.h"
#include "tweak/layout.h"
#include "tweak/panic.h"
#include "tweak/string.h"
#include "tweak/timer.h"
#include "tweak/display.h"
#include "tweak/heap.h"
#include "tweak/pmm.h"
#include "tweak/image.h"
#include "tweak/input.h"
#include "tweak/pipe.h"
#include "tweak/io.h"
#include "tweak/kobject.h"
#include "tweak/volume.h"
#include "tweak/usercopy.h"
#include "tweak/kupdate.h"
#include "tweak/userva.h"

/* Tweak-native syscall layer. Every argument is hostile: handles are checked
 * for type, generation and rights; user pointers go through copy_*_user;
 * sizes and flags are validated before any state changes; every partial
 * failure is unwound before returning. Numbers 0-18 keep their M1-M3
 * contracts (docs/SYSCALLS.md); 19-47 are the M4 additions. */

#define USER_RFLAGS_MASK 0x240DD5ULL /* CF PF AF ZF SF TF DF OF AC ID */

static int lookup(Process *p, i64 id, u32 type, u32 rights, HandleEnt *e) {
    int rc = handle_lookup_rights(&p->handles, id, type, rights, e);
    return rc == 0 ? 0 : rc == -2 ? -TWEAK_ERR_PERM : -TWEAK_ERR_BADH;
}

/* Installs a handle that owns one reference already taken on obj. */
static i64 publish(Process *p, u32 type, KObject *obj, u64 length, u32 rights) {
    i64 id = handle_install(&p->handles, type, 0, length, obj, rights);
    if (id < 0) {
        kobj_unref(obj);
        return -TWEAK_ERR_NOMEM;
    }
    return id;
}

/* ------------------------------------------------------------ M1-M3 calls */

static i64 sys_debug(Process *p, u64 ptr, u64 len) {
    if (len > 256) {
        return -TWEAK_ERR_INVAL;
    }
    char buf[256];
    if (copy_from_user(p->cr3, buf, ptr, len)) {
        return -TWEAK_ERR_FAULT;
    }
    console_write(buf, len);
    return (i64)len;
}

static i64 legacy_map(Process *p, u64 len, u64 pte, u32 rights) {
    UserMapTxn txn;
    u64 cursor;
    if (handle_map_gap(&p->handles, len, &cursor)) {
        return -TWEAK_ERR_NOMEM;
    }
    if (user_map_txn_begin(&txn, cursor, TWEAK_USER_MAP_BASE, TWEAK_USER_MAP_LIMIT, len) != 0) {
        return -TWEAK_ERR_NOMEM;
    }
    u32 mapped = 0;
    for (u64 off = 0; off < txn.bytes; off += TWEAK_PAGE_SIZE) {
        if (proc_map_page(p, txn.base + off, pte) == 0) {
            proc_unmap_pages(p, txn.base, mapped);
            return -TWEAK_ERR_NOMEM;
        }
        mapped++;
        user_map_txn_note(&txn);
    }
    i64 id = handle_open(&p->handles, HANDLE_MAP, txn.base, txn.bytes, rights);
    if (user_map_txn_finish(&txn, &cursor, id >= 0) != 0) {
        if (id >= 0) {
            handle_close(&p->handles, id);
        }
        proc_unmap_pages(p, txn.base, mapped);
        return -TWEAK_ERR_NOMEM;
    }
    return id;
}

static i64 sys_map(Process *p, u64 len) {
    if (len == 0 || len > (1024u * 1024u)) {
        return -TWEAK_ERR_INVAL;
    }
    return legacy_map(p, len, TWEAK_VMM_USER | TWEAK_VMM_WRITE | TWEAK_VMM_NX,
                      HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE | HANDLE_RIGHT_MANAGE);
}

static i64 sys_anon(Process *p, u64 len, u64 prot) {
    if (len == 0 || len > (1024u * 1024u)) {
        return -TWEAK_ERR_INVAL;
    }
    if (prot == 0 || (prot & ~(u64)(TWEAK_PROT_READ | TWEAK_PROT_WRITE | TWEAK_PROT_EXEC)) != 0) {
        return -TWEAK_ERR_INVAL;
    }
    if ((prot & TWEAK_PROT_WRITE) && (prot & TWEAK_PROT_EXEC)) {
        return -TWEAK_ERR_INVAL;
    }
    u64 pte = TWEAK_VMM_USER | TWEAK_VMM_NX;
    u32 rights = HANDLE_RIGHT_READ | HANDLE_RIGHT_MANAGE;
    if (prot & TWEAK_PROT_WRITE) {
        pte |= TWEAK_VMM_WRITE;
        rights |= HANDLE_RIGHT_WRITE;
    }
    if (prot & TWEAK_PROT_EXEC) {
        pte &= ~TWEAK_VMM_NX;
    }
    return legacy_map(p, len, pte, rights);
}

static i64 sys_handle(Process *p, u64 raw) {
    if (raw > 0x7FFFFFFFFFFFFFFFULL) {
        return -TWEAK_ERR_BADH;
    }
    HandleEnt ent;
    if (handle_lookup(&p->handles, (i64)raw, HANDLE_MAP, &ent) != 0 || user_span_ok(ent.base, ent.length) != 0) {
        return -TWEAK_ERR_BADH;
    }
    return (i64)ent.base;
}

static i64 sys_unmap(Process *p, i64 id) {
    HandleEnt ent;
    int rc = lookup(p, id, HANDLE_MAP, HANDLE_RIGHT_WRITE, &ent);
    if (rc) {
        return rc;
    }
    if ((ent.length & 0xFFF) != 0 || ent.length == 0) {
        return -TWEAK_ERR_INVAL;
    }
    u32 pages = (u32)(ent.length / TWEAK_PAGE_SIZE);
    u32 before = p->pages;
    proc_unmap_pages(p, ent.base, pages);
    handle_close(&p->handles, id);
    if (before >= pages && p->pages == before - pages) {
        accept_anon_unmapped(p);
    }
    return 0;
}

static i64 sys_spawn(Process *parent, u64 ptr, u64 len, u64 grant) {
    if (len == 0 || len >= 16) {
        return -TWEAK_ERR_INVAL;
    }
    char name[16];
    if (copy_from_user(parent->cr3, name, ptr, len) != 0) {
        return -TWEAK_ERR_FAULT;
    }
    for (u64 i = 0; i < len; i++) {
        if (!name[i]) {
            return -TWEAK_ERR_INVAL;
        }
    }
    name[len] = 0;
    const u8 *elf = 0;
    u32 elf_len = 0;
    if (accept_image(name, &elf, &elf_len) != 0) {
        accept_spawn_rejected();
        return -TWEAK_ERR_INVAL;
    }
    HandleEnt port_ent;
    if (grant != 0) {
        int rc = lookup(parent, (i64)grant, HANDLE_PORT, HANDLE_RIGHT_SEND, &port_ent);
        if (rc) {
            return rc;
        }
    }
    if (handle_reserve(&parent->handles, 1) != 0) {
        return -TWEAK_ERR_NOMEM;
    }
    Process *child = proc_create(name, elf, elf_len, 1, -1);
    if (!child) {
        return -TWEAK_ERR_NOMEM;
    }
    child->parent_slot = proc_index(parent);
    child->parent_pid = parent->pid;
    child->origin_pid = parent->pid;
    i64 cid = 0;
    if (grant != 0) {
        int port = (int)port_ent.base - 1;
        if (port_ref(port) != 0) {
            cid = -1;
        } else {
            cid = handle_open(&child->handles, HANDLE_PORT, port_ent.base, 0, HANDLE_RIGHT_SEND);
            if (cid < 0) {
                port_unref(port);
            }
        }
    }
    i64 id = -1;
    if (cid >= 0 && kobj_ref(&child->obj) == 0) {
        id = handle_install(&parent->handles, HANDLE_PROC, (u64)proc_index(child), child->pid, &child->obj,
                            HANDLE_RIGHT_WAIT | HANDLE_RIGHT_QUERY | HANDLE_RIGHT_MANAGE);
        if (id < 0) {
            kobj_unref(&child->obj);
        }
    }
    if (id < 0) {
        /* Never ran: tear it down without counting it as an acceptance reap. */
        child->spawned = 0;
        process_kill(child, -1, TWEAK_EXIT_KILLED, 0);
        return -TWEAK_ERR_NOMEM;
    }
    child->inherit_id = cid;
    if (parent->verbose) {
        klog("proc: spawn pid=%u child=%u\n", (unsigned)parent->pid, (unsigned)child->pid);
    }
    return id;
}

static i64 sys_wait(Thread *t, InterruptFrame *frame, i64 id, int *blocked) {
    Process *p = t->proc;
    HandleEnt ent;
    int rc = lookup(p, id, HANDLE_PROC, HANDLE_RIGHT_WAIT, &ent);
    if (rc) {
        return rc;
    }
    Process *child = ent.obj;
    if (!child || child->pid != ent.length) {
        return -TWEAK_ERR_BADH;
    }
    if (child->state == PSTATE_DEAD) {
        i64 status = child->exit_status;
        accept_wait_status(child->name, status);
        proc_handle_close(p, id);
        return status;
    }
    rc = wait_child(t, frame, child, id);
    if (rc) {
        return rc;
    }
    *blocked = 1;
    return 0;
}

static i64 sys_port(Process *p) {
    int port = port_create();
    if (port < 0) {
        return -TWEAK_ERR_NOMEM;
    }
    i64 id = handle_open(&p->handles, HANDLE_PORT, (u64)port + 1, 0, HANDLE_RIGHT_SEND | HANDLE_RIGHT_RECV);
    if (id < 0) {
        port_unref(port);
        return -TWEAK_ERR_NOMEM;
    }
    return id;
}

static i64 sys_send(Process *p, i64 id, u64 ptr, u64 len) {
    HandleEnt ent;
    int rc = lookup(p, id, HANDLE_PORT, HANDLE_RIGHT_SEND, &ent);
    if (rc) {
        return rc;
    }
    if (len == 0 || len > PORT_MSG) {
        return -TWEAK_ERR_INVAL;
    }
    u8 tmp[PORT_MSG];
    if (copy_from_user(p->cr3, tmp, ptr, len) != 0) {
        return -TWEAK_ERR_FAULT;
    }
    int port = (int)ent.base - 1;
    int sent = port_send(port, tmp, (u32)len);
    if (sent == -1) {
        return -TWEAK_ERR_AGAIN;
    }
    if (sent != 0) {
        return -TWEAK_ERR_BADH;
    }
    kobj_signal(port_object(port));
    if (p->verbose) {
        klog("ipc: send pid=%u len=%u\n", (unsigned)p->pid, (unsigned)len);
    }
    return (i64)len;
}

static i64 sys_recv(Thread *t, InterruptFrame *frame, i64 id, u64 ptr, u64 len, int *blocked) {
    Process *p = t->proc;
    HandleEnt ent;
    int rc = lookup(p, id, HANDLE_PORT, HANDLE_RIGHT_RECV, &ent);
    if (rc) {
        if (rc == -TWEAK_ERR_PERM) {
            accept_perm_denied();
        }
        return rc;
    }
    if (len == 0 || len > PORT_MSG) {
        return -TWEAK_ERR_INVAL;
    }
    if (user_span_ok(ptr, len) != 0 || arch_user_accessible(p->cr3, ptr, len, 1) != 0) {
        return -TWEAK_ERR_FAULT;
    }
    int port = (int)ent.base - 1;
    u8 tmp[PORT_MSG];
    u32 n = 0;
    int got = port_recv(port, tmp, (u32)len, &n);
    if (got == -1) {
        rc = wait_recv(t, frame, port, ptr, (u32)len);
        if (rc) {
            return rc;
        }
        *blocked = 1;
        return 0;
    }
    if (got != 0) {
        return -TWEAK_ERR_BADH;
    }
    if (copy_to_user(p->cr3, ptr, tmp, n) != 0) {
        return -TWEAK_ERR_FAULT;
    }
    accept_ipc(p, tmp, n);
    return (i64)n;
}

/* Closing is an ownership operation, independent of current page permissions.
 * Closing the parent's handle to a live child detaches it; the last reference
 * to a dead process releases its record. */
static i64 sys_close(Process *p, i64 id) {
    HandleEnt ent;
    if (handle_get(&p->handles, id, &ent)) {
        return -TWEAK_ERR_BADH;
    }
    if (ent.type == HANDLE_MAP) {
        proc_unmap_pages(p, ent.base, (u32)(ent.length / TWEAK_PAGE_SIZE));
    }
    return proc_handle_close(p, id) ? -TWEAK_ERR_BADH : 0;
}

static i64 sys_protect(Process *p, i64 id, u64 prot) {
    HandleEnt ent;
    int rc = lookup(p, id, HANDLE_MAP, HANDLE_RIGHT_MANAGE, &ent);
    if (rc) {
        return rc;
    }
    if (!prot || (prot & ~7ULL) || ((prot & TWEAK_PROT_WRITE) && (prot & TWEAK_PROT_EXEC))) {
        return -TWEAK_ERR_INVAL;
    }
    u64 flags = TWEAK_VMM_USER;
    if (prot & TWEAK_PROT_WRITE) {
        flags |= TWEAK_VMM_WRITE;
    }
    if (!(prot & TWEAK_PROT_EXEC)) {
        flags |= TWEAK_VMM_NX;
    }
    return arch_user_protect(p->cr3, ent.base, ent.length, flags) ? -TWEAK_ERR_FAULT : 0;
}

/* ---------------------------------------------------------- handle dup */

static int handle_take_ref(const HandleEnt *e) {
    if (e->type == HANDLE_PORT) {
        return port_ref((int)e->base - 1);
    }
    return kobj_ref((KObject *)e->obj);
}

static void handle_drop_ref(const HandleEnt *e) {
    if (e->type == HANDLE_PORT) {
        port_unref((int)e->base - 1);
    } else {
        kobj_unref((KObject *)e->obj);
    }
}

/* Generic duplication: same object, rights narrowed (never amplified), into
 * the caller's table or into a target process named by a MANAGE handle.
 * Address-range MAP records are unique owners and are not duplicable. */
static i64 dup_into(Process *p, i64 id, u64 rights, Process *dst, u32 only_type) {
    HandleEnt e;
    if (handle_get(&p->handles, id, &e) || e.type == HANDLE_MAP || (only_type && e.type != only_type)) {
        return -TWEAK_ERR_BADH;
    }
    /* MANAGE on a thread implies the M5 thread-control rights, so a MANAGE
     * handle may be narrowed to any of them (never widened past them). */
    u64 effective = e.flags;
    if (e.type == HANDLE_THREAD && (e.flags & HANDLE_RIGHT_MANAGE)) {
        effective |= HANDLE_RIGHT_SUSPEND | HANDLE_RIGHT_CONTEXT | HANDLE_RIGHT_ALERT;
    }
    if (rights == 0 || (rights & ~effective)) {
        return -TWEAK_ERR_PERM;
    }
    if (handle_take_ref(&e)) {
        return -TWEAK_ERR_NOMEM;
    }
    i64 nid = handle_install(&dst->handles, e.type, e.base, e.length, e.obj, (u32)rights);
    if (nid < 0) {
        handle_drop_ref(&e);
        return -TWEAK_ERR_NOMEM;
    }
    return nid;
}

static i64 sys_handle_dup(Process *p, i64 id, u64 rights, i64 target) {
    Process *dst = p;
    if (target != 0) {
        HandleEnt te;
        int rc = lookup(p, target, HANDLE_PROC, HANDLE_RIGHT_MANAGE, &te);
        if (rc) {
            return rc;
        }
        dst = te.obj;
        if (!dst || dst->state != PSTATE_LIVE) {
            return -TWEAK_ERR_STATE;
        }
    }
    return dup_into(p, id, rights, dst, 0);
}

/* A copy, in this process, of a handle another process holds. The caller
 * needs MANAGE on that process (its parent has it): Windows' DuplicateHandle
 * from a child, which Chromium's IPC broker uses to take the handles its
 * helpers send. The source handle stays where it is. */
static i64 sys_handle_dup_from(Process *p, i64 proc, i64 id, u64 rights) {
    HandleEnt pe;
    int rc = lookup(p, proc, HANDLE_PROC, HANDLE_RIGHT_MANAGE, &pe);
    if (rc) {
        return rc;
    }
    Process *src = pe.obj;
    if (!src || src->state != PSTATE_LIVE) {
        return -TWEAK_ERR_STATE;
    }
    if (rights == 0) {
        /* 0: the rights the source handle has (DUPLICATE_SAME_ACCESS). */
        HandleEnt se;
        if (handle_get(&src->handles, id, &se)) {
            return -TWEAK_ERR_BADH;
        }
        rights = se.flags;
    }
    return dup_into(src, id, rights, p, 0);
}

static i64 sys_handle_info(Process *p, i64 id) {
    HandleEnt e;
    if (handle_get(&p->handles, id, &e)) {
        return -TWEAK_ERR_BADH;
    }
    return ((i64)e.type << 32) | (i64)e.flags;
}

/* ------------------------------------------------------------- threads */

static i64 sys_thread_create(Process *p, u64 entry, u64 stack, u64 arg, u64 flags, u64 fs, u64 gs) {
    if (flags & ~(u64)TWEAK_THREAD_SUSPENDED) {
        return -TWEAK_ERR_INVAL;
    }
    if (handle_reserve(&p->handles, 1) != 0) {
        return -TWEAK_ERR_NOMEM;
    }
    Thread *nt = 0;
    int rc = thread_spawn(p, entry, stack, arg, fs, gs, &nt);
    if (rc) {
        return rc;
    }
    nt->suspend = (flags & TWEAK_THREAD_SUSPENDED) ? 1 : 0;
    if (kobj_ref(&nt->obj) == 0) {
        i64 id = handle_install(&p->handles, HANDLE_THREAD, 0, nt->tid, &nt->obj,
                                HANDLE_RIGHT_WAIT | HANDLE_RIGHT_QUERY | HANDLE_RIGHT_MANAGE);
        if (id >= 0) {
            return id;
        }
        kobj_unref(&nt->obj);
    }
    thread_kill(nt, 0, TWEAK_EXIT_KILLED, 0);
    return -TWEAK_ERR_NOMEM;
}

static i64 sys_tls_set(Thread *t, u64 which, u64 base) {
    if (which > TWEAK_TLS_GS || base >= TWEAK_USER_LIMIT) {
        return -TWEAK_ERR_INVAL;
    }
    thread_set_tls(t, (u32)which, base);
    return 0;
}

static i64 sys_tls_get(Thread *t, u64 which) {
    if (which > TWEAK_TLS_GS) {
        return -TWEAK_ERR_INVAL;
    }
    thread_sync_tls(t);
    return (i64)(which == TWEAK_TLS_FS ? t->fs_base : t->gs_base);
}

static i64 sys_exit_info(Process *p, i64 id, u64 ptr, u64 size) {
    HandleEnt e;
    if (handle_get(&p->handles, id, &e) || (e.type != HANDLE_PROC && e.type != HANDLE_THREAD)) {
        return -TWEAK_ERR_BADH;
    }
    if (!(e.flags & HANDLE_RIGHT_QUERY)) {
        return -TWEAK_ERR_PERM;
    }
    if (size < sizeof(TweakExitInfo)) {
        return -TWEAK_ERR_INVAL;
    }
    TweakExitInfo info;
    tweak_memset(&info, 0, sizeof(info));
    info.size = sizeof(info);
    if (e.type == HANDLE_PROC) {
        Process *c = e.obj;
        if (c->state != PSTATE_DEAD) {
            return -TWEAK_ERR_STATE;
        }
        info.reason = c->exit_reason;
        info.status = c->exit_status;
        info.detail = c->exit_detail;
        info.id = c->pid;
    } else {
        Thread *th = (Thread *)(uptr)((u8 *)e.obj - __builtin_offsetof(Thread, obj));
        if (th->state != PROC_DEAD) {
            return -TWEAK_ERR_STATE;
        }
        info.reason = th->exit_reason;
        info.status = th->exit_status;
        info.detail = th->exit_detail;
        info.id = th->tid;
    }
    return copy_to_user(p->cr3, ptr, &info, sizeof(info)) ? -TWEAK_ERR_FAULT : 0;
}

/* --------------------------------------------------------------- waits */

static int waitable(Process *p, i64 id, KObject **out) {
    HandleEnt e;
    if (handle_get(&p->handles, id, &e)) {
        return -TWEAK_ERR_BADH;
    }
    u32 need = HANDLE_RIGHT_WAIT;
    KObject *o = e.obj;
    switch (e.type) {
    case HANDLE_PROC:
    case HANDLE_THREAD:
    case HANDLE_EVENT:
    case HANDLE_SEMAPHORE:
    case HANDLE_MUTEX:
    case HANDLE_COMPLETION:
    case HANDLE_PIPE:
    case HANDLE_INPUT:
        break;
    case HANDLE_PORT:
        need = HANDLE_RIGHT_RECV;
        o = port_object((int)e.base - 1);
        break;
    default:
        return -TWEAK_ERR_BADH;
    }
    if (!o) {
        return -TWEAK_ERR_BADH;
    }
    if ((e.flags & need) != need) {
        return -TWEAK_ERR_PERM;
    }
    *out = o;
    return 0;
}

static i64 sys_wait_any(Thread *t, InterruptFrame *frame, const i64 *ids, u64 count, u64 timeout, int all,
                        int alertable, int *blocked) {
    KObject *objs[TWEAK_WAIT_MAX];
    for (u64 i = 0; i < count; i++) {
        int rc = waitable(t->proc, ids[i], &objs[i]);
        if (rc) {
            return rc;
        }
    }
    return wait_objects(t, frame, objs, (u32)count, timeout, all, alertable, blocked);
}

/* ----------------------------------------------------------- sync objects */

static i64 sys_event_create(Process *p, u64 flags) {
    if (flags & ~(u64)(TWEAK_EVENT_MANUAL | TWEAK_EVENT_SIGNALED)) {
        return -TWEAK_ERR_INVAL;
    }
    if (handle_reserve(&p->handles, 1) != 0) {
        return -TWEAK_ERR_NOMEM;
    }
    KEvent *e = event_create(flags & TWEAK_EVENT_MANUAL, flags & TWEAK_EVENT_SIGNALED);
    if (!e) {
        return -TWEAK_ERR_NOMEM;
    }
    return publish(p, HANDLE_EVENT, &e->obj, 0, HANDLE_RIGHT_WAIT | HANDLE_RIGHT_SIGNAL | HANDLE_RIGHT_QUERY);
}

static i64 sys_event_op(Process *p, i64 id, int set) {
    HandleEnt e;
    int rc = lookup(p, id, HANDLE_EVENT, HANDLE_RIGHT_SIGNAL, &e);
    if (rc) {
        return rc;
    }
    return set ? event_set(e.obj) : event_reset(e.obj);
}

static i64 sys_sem_create(Process *p, u64 initial, u64 max) {
    if (max == 0 || max > TWEAK_SEM_MAX || initial > max) {
        return -TWEAK_ERR_INVAL;
    }
    if (handle_reserve(&p->handles, 1) != 0) {
        return -TWEAK_ERR_NOMEM;
    }
    KSemaphore *s = semaphore_create((u32)initial, (u32)max);
    if (!s) {
        return -TWEAK_ERR_NOMEM;
    }
    return publish(p, HANDLE_SEMAPHORE, &s->obj, 0, HANDLE_RIGHT_WAIT | HANDLE_RIGHT_SIGNAL | HANDLE_RIGHT_QUERY);
}

static i64 sys_sem_release(Process *p, i64 id, u64 count) {
    HandleEnt e;
    int rc = lookup(p, id, HANDLE_SEMAPHORE, HANDLE_RIGHT_SIGNAL, &e);
    if (rc) {
        return rc;
    }
    if (count == 0 || count > TWEAK_SEM_MAX) {
        return -TWEAK_ERR_INVAL;
    }
    u32 prev = 0;
    return semaphore_release(e.obj, (u32)count, &prev) ? -TWEAK_ERR_STATE : (i64)prev;
}

/* --------------------------------------------------------------- mutexes */

static i64 sys_mutex_create(Thread *t, u64 flags) {
    Process *p = t->proc;
    if (flags & ~(u64)TWEAK_MUTEX_OWNED) {
        return -TWEAK_ERR_INVAL;
    }
    if (handle_reserve(&p->handles, 1) != 0) {
        return -TWEAK_ERR_NOMEM;
    }
    KMutex *m = mutex_create((flags & TWEAK_MUTEX_OWNED) ? t : 0);
    if (!m) {
        return -TWEAK_ERR_NOMEM;
    }
    return publish(p, HANDLE_MUTEX, &m->obj, 0, HANDLE_RIGHT_WAIT | HANDLE_RIGHT_QUERY);
}

/* Only the owning thread releases; no handle right beyond a live mutex
 * handle is needed (ownership is the authority, as in NT). */
static i64 sys_mutex_release(Thread *t, i64 id) {
    HandleEnt e;
    int rc = lookup(t->proc, id, HANDLE_MUTEX, 0, &e);
    if (rc) {
        return rc;
    }
    u32 prev = 0;
    return mutex_release(e.obj, t, &prev) ? -TWEAK_ERR_PERM : (i64)prev;
}

/* ------------------------------------------------------------- sections */

static i64 sys_section_create(Process *p, u64 size, u64 flags) {
    if (flags & ~(u64)TWEAK_SECTION_IMAGE) {
        return -TWEAK_ERR_INVAL;
    }
    if (handle_reserve(&p->handles, 1) != 0) {
        return -TWEAK_ERR_NOMEM;
    }
    int err = 0;
    Section *s = section_create(size, (flags & TWEAK_SECTION_IMAGE) != 0, &err);
    if (!s) {
        return err;
    }
    return publish(p, HANDLE_SECTION, &s->obj, size,
                   HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE | HANDLE_RIGHT_EXEC | HANDLE_RIGHT_QUERY);
}

static i64 sys_section_map(Process *p, i64 id, u64 base, u64 prot, u64 offset, u64 size) {
    HandleEnt e;
    if (prot == 0 || prot > 7) {
        return -TWEAK_ERR_INVAL;
    }
    u32 need = HANDLE_RIGHT_READ;
    if (prot & TWEAK_PROT_WRITE) {
        need |= HANDLE_RIGHT_WRITE;
    }
    if (prot & TWEAK_PROT_EXEC) {
        need |= HANDLE_RIGHT_EXEC;
    }
    int rc = lookup(p, id, HANDLE_SECTION, need, &e);
    if (rc) {
        return rc;
    }
    u64 at = 0;
    rc = vm_map_section(&p->vm, e.obj, base, (u32)prot, offset, size, &at);
    return rc ? rc : (i64)at;
}

/* ------------------------------------------------------------ exceptions */

static i64 sys_exc_handler(Process *p, u64 entry) {
    if (entry >= TWEAK_USER_LIMIT) {
        return -TWEAK_ERR_INVAL;
    }
    u64 prev = p->exc_handler;
    p->exc_handler = entry;
    return (i64)prev;
}

/* ------------------------------------------------- user register restore */

/* The only way user-supplied register state reaches a saved frame
 * (EXC_RETURN, APC_RETURN, THREAD_SET_CONTEXT). RIP must be a nonzero
 * canonical user address and RSP canonical user; CS/SS are forced to the
 * user selectors and RFLAGS is reduced to user-owned bits with IF and the
 * reserved bit set, so no record can make IRETQ fault in the kernel, raise
 * IOPL, set NT/VM/RF, or return to ring 0. */
static int user_control_ok(u64 rip, u64 rsp) {
    return rip != 0 && rip < TWEAK_USER_LIMIT && rsp < TWEAK_USER_LIMIT;
}

static void apply_control(InterruptFrame *f, u64 rip, u64 rsp, u64 rflags) {
    f->rip = rip;
    f->rsp = rsp;
    f->rflags = (rflags & USER_RFLAGS_MASK) | 0x202;
    f->cs = TWEAK_USER_CS;
    f->ss = TWEAK_USER_SS;
}

#define APPLY_GPRS(f, r)                                                                                               \
    do {                                                                                                               \
        (f)->rax = (r).rax;                                                                                            \
        (f)->rbx = (r).rbx;                                                                                            \
        (f)->rcx = (r).rcx;                                                                                            \
        (f)->rdx = (r).rdx;                                                                                            \
        (f)->rsi = (r).rsi;                                                                                            \
        (f)->rdi = (r).rdi;                                                                                            \
        (f)->rbp = (r).rbp;                                                                                            \
        (f)->r8 = (r).r8;                                                                                              \
        (f)->r9 = (r).r9;                                                                                              \
        (f)->r10 = (r).r10;                                                                                            \
        (f)->r11 = (r).r11;                                                                                            \
        (f)->r12 = (r).r12;                                                                                            \
        (f)->r13 = (r).r13;                                                                                            \
        (f)->r14 = (r).r14;                                                                                            \
        (f)->r15 = (r).r15;                                                                                            \
    } while (0)

#define CAPTURE_GPRS(r, f)                                                                                             \
    do {                                                                                                               \
        (r).rax = (f)->rax;                                                                                            \
        (r).rbx = (f)->rbx;                                                                                            \
        (r).rcx = (f)->rcx;                                                                                            \
        (r).rdx = (f)->rdx;                                                                                            \
        (r).rsi = (f)->rsi;                                                                                            \
        (r).rdi = (f)->rdi;                                                                                            \
        (r).rbp = (f)->rbp;                                                                                            \
        (r).r8 = (f)->r8;                                                                                              \
        (r).r9 = (f)->r9;                                                                                              \
        (r).r10 = (f)->r10;                                                                                            \
        (r).r11 = (f)->r11;                                                                                            \
        (r).r12 = (f)->r12;                                                                                            \
        (r).r13 = (f)->r13;                                                                                            \
        (r).r14 = (f)->r14;                                                                                            \
        (r).r15 = (f)->r15;                                                                                            \
    } while (0)

/* Restores a (possibly edited) exception record into the thread's frame. */
static i64 exc_continue(Thread *t, InterruptFrame *f, u64 recp) {
    TweakExceptionRecord r;
    if (copy_from_user(t->proc->cr3, &r, recp, sizeof(r)) != 0) {
        return -TWEAK_ERR_FAULT;
    }
    if (r.size != sizeof(r) || r.version != TWEAK_EXC_VERSION) {
        return -TWEAK_ERR_INVAL;
    }
    if (!user_control_ok(r.rip, r.rsp)) {
        return -TWEAK_ERR_INVAL;
    }
    apply_control(f, r.rip, r.rsp, r.rflags);
    APPLY_GPRS(f, r);
    t->in_exception = 0;
    sched_force_iret();
    return 0;
}

/* ------------------------------------------------------- thread control */

/* Thread handle with the given right, or MANAGE (full control). */
static int thread_handle(Process *p, i64 id, u32 right, Thread **out) {
    HandleEnt e;
    if (handle_get(&p->handles, id, &e) || e.type != HANDLE_THREAD || !e.obj) {
        return -TWEAK_ERR_BADH;
    }
    if (!(e.flags & (right | HANDLE_RIGHT_MANAGE))) {
        return -TWEAK_ERR_PERM;
    }
    *out = (Thread *)(uptr)((u8 *)e.obj - __builtin_offsetof(Thread, obj));
    return 0;
}

static int thread_live(const Thread *t) {
    return t->state != PROC_DEAD && t->state != PROC_UNUSED && t->proc && t->proc->state == PSTATE_LIVE;
}

static i64 sys_get_context(Thread *self, InterruptFrame *frame, i64 id, u64 ptr, u64 size) {
    Thread *t = 0;
    int rc = thread_handle(self->proc, id, HANDLE_RIGHT_CONTEXT, &t);
    if (rc) {
        return rc;
    }
    if (size < sizeof(TweakThreadContext)) {
        return -TWEAK_ERR_INVAL;
    }
    if (!thread_live(t)) {
        return -TWEAK_ERR_STATE;
    }
    /* UP: any thread other than the caller is stopped with its frame saved,
     * so this is a consistent snapshot. (SMP: a thread running on another
     * CPU must be suspended and drained first.) */
    InterruptFrame *f = t == self ? frame : t->frame;
    static TweakThreadContext c; /* 1 KiB; the kernel is non-preemptible */
    tweak_memset(&c, 0, sizeof(c));
    c.size = sizeof(c);
    c.version = TWEAK_CONTEXT_VERSION;
    c.flags = TWEAK_CONTEXT_CONTROL | TWEAK_CONTEXT_INTEGER | TWEAK_CONTEXT_SEGMENTS | TWEAK_CONTEXT_FLOATING;
    c.rip = f->rip;
    c.rsp = f->rsp;
    c.rflags = f->rflags;
    CAPTURE_GPRS(c, f);
    thread_sync_tls(t);
    c.fs_base = t->fs_base;
    c.gs_base = t->gs_base;
    thread_sync_fpu(t);
    c.xstate_mask = TWEAK_XSTATE_X87 | TWEAK_XSTATE_SSE;
    arch_fpu_export(t->fpu, c.fxsave, c.ymm_hi, &c.xstate_mask);
    if (c.xstate_mask & TWEAK_XSTATE_AVX) {
        c.flags |= TWEAK_CONTEXT_XSTATE;
    }
    return copy_to_user(self->proc->cr3, ptr, &c, sizeof(c)) ? -TWEAK_ERR_FAULT : 0;
}

/* Another thread's context may be changed only while it is suspended (so it
 * cannot be mid-flight on another CPU later); the caller may change its own.
 * Everything is validated before anything is applied. */
static i64 sys_set_context(Thread *self, InterruptFrame *frame, i64 id, u64 ptr, u64 size, int *restored) {
    Thread *t = 0;
    int rc = thread_handle(self->proc, id, HANDLE_RIGHT_CONTEXT, &t);
    if (rc) {
        return rc;
    }
    if (size < sizeof(TweakThreadContext)) {
        return -TWEAK_ERR_INVAL;
    }
    if (!thread_live(t) || (t != self && t->suspend == 0)) {
        return -TWEAK_ERR_STATE;
    }
    static TweakThreadContext c;
    if (copy_from_user(self->proc->cr3, &c, ptr, sizeof(c)) != 0) {
        return -TWEAK_ERR_FAULT;
    }
    if (c.size != sizeof(c) || c.version != TWEAK_CONTEXT_VERSION || (c.flags & ~TWEAK_CONTEXT_ALL)) {
        return -TWEAK_ERR_INVAL;
    }
    if ((c.flags & TWEAK_CONTEXT_CONTROL) && !user_control_ok(c.rip, c.rsp)) {
        return -TWEAK_ERR_INVAL;
    }
    if ((c.flags & TWEAK_CONTEXT_SEGMENTS) && (c.fs_base >= TWEAK_USER_LIMIT || c.gs_base >= TWEAK_USER_LIMIT)) {
        return -TWEAK_ERR_INVAL;
    }
    if (c.flags & (TWEAK_CONTEXT_FLOATING | TWEAK_CONTEXT_XSTATE)) {
        thread_sync_fpu(t);
        /* Builds a candidate image and rejects anything the restore
         * instruction would fault on (reserved MXCSR bits, AVX when off). */
        if (arch_fpu_import(t->fpu, (c.flags & TWEAK_CONTEXT_FLOATING) ? c.fxsave : 0,
                            (c.flags & TWEAK_CONTEXT_XSTATE) ? c.ymm_hi : 0) != 0) {
            return -TWEAK_ERR_INVAL;
        }
        thread_load_fpu(t);
    }
    InterruptFrame *f = t == self ? frame : t->frame;
    if (c.flags & TWEAK_CONTEXT_CONTROL) {
        apply_control(f, c.rip, c.rsp, c.rflags);
    }
    if (c.flags & TWEAK_CONTEXT_INTEGER) {
        APPLY_GPRS(f, c);
    }
    if (c.flags & TWEAK_CONTEXT_SEGMENTS) {
        thread_set_tls(t, TWEAK_TLS_FS, c.fs_base);
        thread_set_tls(t, TWEAK_TLS_GS, c.gs_base);
    }
    if (t == self) {
        sched_force_iret();
        /* Like NtContinue: the caller resumes in the new context, including
         * its rax when INTEGER was supplied. */
        *restored = (c.flags & TWEAK_CONTEXT_INTEGER) != 0;
    }
    return 0;
}

static i64 sys_apc_return(Thread *t, InterruptFrame *f, u64 recp) {
    TweakApcRecord r;
    if (copy_from_user(t->proc->cr3, &r, recp, sizeof(r)) != 0) {
        return -TWEAK_ERR_FAULT;
    }
    if (r.size != sizeof(r) || r.version != TWEAK_APC_VERSION || !user_control_ok(r.rip, r.rsp)) {
        return -TWEAK_ERR_INVAL;
    }
    apply_control(f, r.rip, r.rsp, r.rflags);
    APPLY_GPRS(f, r);
    sched_force_iret();
    /* Test-alert: the next queued APC is delivered before the interrupted
     * context runs again, as NtContinue(..., TRUE) does. */
    if (t->apc_count) {
        t->apc_deliver = 1;
    }
    return 0;
}

/* HANDLE_LIMIT: 0 queries; otherwise sets the caller's growth ceiling
 * (16..HANDLE_TABLE_MAX, never below the allocated capacity). Returns the
 * previous limit. Raising it allocates nothing; the table grows on demand. */
static i64 sys_handle_limit(Process *p, u64 limit) {
    if (limit == 0) {
        return p->handles.limit;
    }
    u32 prev = 0;
    if (limit > HANDLE_TABLE_MAX || handle_set_limit(&p->handles, (u32)limit, &prev) != 0) {
        return -TWEAK_ERR_INVAL;
    }
    return prev;
}

static i64 sys_abi_info(u64 which) {
    if (which == TWEAK_ABI_INFO_VERSION) {
        return TWEAK_ABI_VERSION;
    }
    if (which == TWEAK_ABI_INFO_SYSCALLS) {
        return TWEAK_SYS_COUNT;
    }
    if (which == TWEAK_ABI_INFO_FEATURES) {
        return TWEAK_FEATURE_THREADS | TWEAK_FEATURE_FPU | TWEAK_FEATURE_TLS | TWEAK_FEATURE_WAIT |
               TWEAK_FEATURE_EVENT | TWEAK_FEATURE_SEMAPHORE | TWEAK_FEATURE_DUP | TWEAK_FEATURE_VM |
               TWEAK_FEATURE_SECTION | TWEAK_FEATURE_EXCEPTION | TWEAK_FEATURE_HANDLE_GROWTH |
               TWEAK_FEATURE_WAIT_ALL | TWEAK_FEATURE_MUTEX | TWEAK_FEATURE_SUSPEND | TWEAK_FEATURE_CONTEXT |
               TWEAK_FEATURE_APC | TWEAK_FEATURE_NAMESPACE | TWEAK_FEATURE_IMAGE_SECTION | TWEAK_FEATURE_FILE |
               TWEAK_FEATURE_COMPLETION | TWEAK_FEATURE_STORAGE | TWEAK_FEATURE_PE_IMAGE | TWEAK_FEATURE_SPAWN |
               TWEAK_FEATURE_PIPE | TWEAK_FEATURE_INPUT | TWEAK_FEATURE_DISPLAY | TWEAK_FEATURE_FS_WRITE |
               TWEAK_FEATURE_FS_SNAPSHOT | TWEAK_FEATURE_BOOT_TRIAL |
               TWEAK_FEATURE_POINTER | TWEAK_FEATURE_WALL_CLOCK | TWEAK_FEATURE_INPUT_INFO;
    }
    return -TWEAK_ERR_INVAL;
}

/* ------------------------------------------------------------- namespace */

/* Maps an NS class to the handle type and the rights a creator/opener gets.
 * The rights are the same set the type's own create call grants. */
static int ns_class(u64 cls, u32 *htype, u32 *rights) {
    switch (cls) {
    case TWEAK_NS_EVENT:
        *htype = HANDLE_EVENT;
        *rights = HANDLE_RIGHT_WAIT | HANDLE_RIGHT_SIGNAL | HANDLE_RIGHT_QUERY;
        return 0;
    case TWEAK_NS_SEMAPHORE:
        *htype = HANDLE_SEMAPHORE;
        *rights = HANDLE_RIGHT_WAIT | HANDLE_RIGHT_SIGNAL | HANDLE_RIGHT_QUERY;
        return 0;
    case TWEAK_NS_MUTEX:
        *htype = HANDLE_MUTEX;
        *rights = HANDLE_RIGHT_WAIT | HANDLE_RIGHT_QUERY;
        return 0;
    case TWEAK_NS_SECTION:
        *htype = HANDLE_SECTION;
        *rights = HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE | HANDLE_RIGHT_EXEC | HANDLE_RIGHT_QUERY;
        return 0;
    default:
        return -1;
    }
}

/* Copies and validates a user name into buf (NAME_MAX). */
static int ns_copy_name(Process *p, u64 ptr, u64 len, char *buf) {
    if (len == 0 || len >= TWEAK_NAME_MAX) {
        return -TWEAK_ERR_INVAL;
    }
    if (copy_from_user(p->cr3, buf, ptr, len) != 0) {
        return -TWEAK_ERR_FAULT;
    }
    buf[len] = 0;
    if (!namespace_name_ok(buf, len)) {
        return -TWEAK_ERR_INVAL;
    }
    return 0;
}

/* Handle type to KObject kind, and the byte length publish records (only
 * sections carry one, as in the M4 SECTION_CREATE path). */
static u32 htype_to_kobj(u32 htype) {
    switch (htype) {
    case HANDLE_EVENT: return KOBJ_EVENT;
    case HANDLE_SEMAPHORE: return KOBJ_SEMAPHORE;
    case HANDLE_MUTEX: return KOBJ_MUTEX;
    case HANDLE_SECTION: return KOBJ_SECTION;
    default: return KOBJ_NONE;
    }
}

static u64 ns_length(const KObject *o, u32 htype) {
    return htype == HANDLE_SECTION ? (u64)((const Section *)o)->pages * TWEAK_PAGE_SIZE : 0;
}

/* Creates a fresh object of the class with the two type-specific arguments. */
static KObject *ns_make(u64 cls, u64 a0, u64 a1, int *err) {
    *err = -TWEAK_ERR_INVAL;
    if (cls == TWEAK_NS_EVENT) {
        if (a0 & ~(u64)(TWEAK_EVENT_MANUAL | TWEAK_EVENT_SIGNALED)) {
            return 0;
        }
        KEvent *e = event_create(a0 & TWEAK_EVENT_MANUAL, a0 & TWEAK_EVENT_SIGNALED);
        *err = e ? 0 : -TWEAK_ERR_NOMEM;
        return e ? &e->obj : 0;
    }
    if (cls == TWEAK_NS_SEMAPHORE) {
        if (a1 == 0 || a1 > TWEAK_SEM_MAX || a0 > a1) {
            return 0;
        }
        KSemaphore *s = semaphore_create((u32)a0, (u32)a1);
        *err = s ? 0 : -TWEAK_ERR_NOMEM;
        return s ? &s->obj : 0;
    }
    if (cls == TWEAK_NS_MUTEX) {
        if (a0 & ~(u64)TWEAK_MUTEX_OWNED) {
            return 0;
        }
        KMutex *m = mutex_create((a0 & TWEAK_MUTEX_OWNED) ? thread_current() : 0);
        *err = m ? 0 : -TWEAK_ERR_NOMEM;
        return m ? &m->obj : 0;
    }
    if (cls == TWEAK_NS_SECTION) {
        if (a1 != 0) {
            return 0;
        }
        Section *sec = section_create(a0, 0, err);
        return sec ? &sec->obj : 0;
    }
    return 0;
}

static i64 sys_ns_create(Process *p, u64 ptr, u64 len, u64 cls, u64 flags, u64 a0, u64 a1) {
    u32 htype, rights;
    if (ns_class(cls, &htype, &rights) != 0 || (flags & ~(u64)TWEAK_NS_OPEN_IF_EXISTS)) {
        return -TWEAK_ERR_INVAL;
    }
    char name[NAME_MAX];
    int rc = ns_copy_name(p, ptr, len, name);
    if (rc) {
        return rc;
    }
    if (handle_reserve(&p->handles, 1) != 0) {
        return -TWEAK_ERR_NOMEM;
    }
    /* Any existing name (of any class) is a collision. With OPEN_IF_EXISTS
     * and a matching class, open it; otherwise STATE. */
    u32 present = namespace_type_at(name);
    if (present != KOBJ_NONE) {
        if (!(flags & TWEAK_NS_OPEN_IF_EXISTS) || present != htype_to_kobj(htype)) {
            return -TWEAK_ERR_STATE;
        }
        KObject *existing = namespace_lookup(name, present);
        if (!existing) {
            return -TWEAK_ERR_STATE;
        }
        return publish(p, htype, existing, ns_length(existing, htype), rights);
    }
    int err = 0;
    KObject *o = ns_make(cls, a0, a1, &err);
    if (!o) {
        return err;
    }
    if (namespace_insert(o, name) < 0) {
        kobj_unref(o); /* table full: destroy the just-created object */
        return -TWEAK_ERR_NOMEM;
    }
    return publish(p, htype, o, ns_length(o, htype), rights);
}

static i64 sys_ns_open(Process *p, u64 ptr, u64 len, u64 cls, u64 want_rights) {
    u32 htype, rights;
    if (ns_class(cls, &htype, &rights) != 0) {
        return -TWEAK_ERR_INVAL;
    }
    if (want_rights == 0 || (want_rights & ~(u64)rights)) {
        return -TWEAK_ERR_PERM;
    }
    char name[NAME_MAX];
    int rc = ns_copy_name(p, ptr, len, name);
    if (rc) {
        return rc;
    }
    if (handle_reserve(&p->handles, 1) != 0) {
        return -TWEAK_ERR_NOMEM;
    }
    KObject *o = namespace_lookup(name, htype_to_kobj(htype));
    if (!o) {
        return -TWEAK_ERR_BADH;
    }
    return publish(p, htype, o, ns_length(o, htype), (u32)want_rights);
}

/* Names an existing object, so a program can create it first and share it
 * when the name turns out to be free. */
static i64 sys_ns_publish(Process *p, i64 id, u64 ptr, u64 len) {
    HandleEnt e;
    static const u32 types[] = {HANDLE_EVENT, HANDLE_SEMAPHORE, HANDLE_MUTEX, HANDLE_SECTION};
    int rc = -TWEAK_ERR_BADH;
    for (u32 i = 0; i < 4 && rc == -TWEAK_ERR_BADH; i++) {
        rc = lookup(p, id, types[i], HANDLE_RIGHT_QUERY, &e);
    }
    char name[NAME_MAX];
    if (rc || (rc = ns_copy_name(p, ptr, len, name)) != 0) {
        return rc;
    }
    KObject *o = (KObject *)e.obj;
    if (o->name_slot || namespace_type_at(name) != KOBJ_NONE) {
        return -TWEAK_ERR_STATE;
    }
    return namespace_insert(o, name) < 0 ? -TWEAK_ERR_NOMEM : 0;
}

/* --------------------------------------------------------------- I/O */

static KFile *file_of(const HandleEnt *e) {
    return (KFile *)(uptr)((u8 *)e->obj - __builtin_offsetof(KFile, obj));
}
static KCompletion *comp_of(const HandleEnt *e) {
    return (KCompletion *)(uptr)((u8 *)e->obj - __builtin_offsetof(KCompletion, obj));
}

static i64 sys_file_create(Process *p, u64 initial, u64 cap) {
    if (handle_reserve(&p->handles, 1) != 0) {
        return -TWEAK_ERR_NOMEM;
    }
    int err = 0;
    KFile *f = file_create(initial, cap, &err);
    if (!f) {
        return err;
    }
    return publish(p, HANDLE_FILE, &f->obj, 0, HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE | HANDLE_RIGHT_QUERY);
}

static i64 sys_file_rw(Process *p, i64 id, u64 user, u64 len, u64 offset, int write) {
    HandleEnt e;
    int rc = lookup(p, id, HANDLE_FILE, write ? HANDLE_RIGHT_WRITE : HANDLE_RIGHT_READ, &e);
    if (rc) {
        return rc;
    }
    if (len && user_span_ok(user, len) != 0) {
        return -TWEAK_ERR_FAULT;
    }
    return write ? file_write(file_of(&e), p->cr3, user, len, offset)
                 : file_read(file_of(&e), p->cr3, user, len, offset);
}

static i64 sys_file_query(Process *p, i64 id, u64 ptr) {
    HandleEnt e;
    int rc = lookup(p, id, HANDLE_FILE, HANDLE_RIGHT_QUERY, &e);
    if (rc) {
        return rc;
    }
    TweakFileInfo info;
    file_info(file_of(&e), &info.size, &info.capacity);
    return copy_to_user(p->cr3, ptr, &info, sizeof(info)) ? -TWEAK_ERR_FAULT : 0;
}

static i64 sys_completion_create(Process *p) {
    if (handle_reserve(&p->handles, 1) != 0) {
        return -TWEAK_ERR_NOMEM;
    }
    int err = 0;
    KCompletion *c = completion_create(&err);
    if (!c) {
        return err;
    }
    return publish(p, HANDLE_COMPLETION, &c->obj, 0,
                   HANDLE_RIGHT_WAIT | HANDLE_RIGHT_SIGNAL | HANDLE_RIGHT_QUERY);
}

static i64 sys_completion_post(Process *p, i64 id, u64 key, i64 status, u64 info) {
    HandleEnt e;
    int rc = lookup(p, id, HANDLE_COMPLETION, HANDLE_RIGHT_SIGNAL, &e);
    if (rc) {
        return rc;
    }
    return completion_post(comp_of(&e), key, status, info) ? -TWEAK_ERR_AGAIN : 0;
}

static i64 sys_completion_get(Thread *t, InterruptFrame *frame, i64 id, u64 ptr, u64 timeout, int *blocked) {
    Process *p = t->proc;
    HandleEnt e;
    int rc = lookup(p, id, HANDLE_COMPLETION, HANDLE_RIGHT_WAIT, &e);
    if (rc) {
        return rc;
    }
    if (user_span_ok(ptr, sizeof(TweakIoCompletion)) != 0 ||
        arch_user_accessible(p->cr3, ptr, sizeof(TweakIoCompletion), 1) != 0) {
        return -TWEAK_ERR_FAULT;
    }
    KCompletion *c = comp_of(&e);
    IoCompletion rec;
    if (completion_dequeue(c, &rec) == 0) {
        return copy_to_user(p->cr3, ptr, &rec, sizeof(rec)) ? -TWEAK_ERR_FAULT : 0;
    }
    if (timeout == 0) {
        return TWEAK_WAIT_TIMEOUT;
    }
    rc = wait_completion(t, frame, c, ptr);
    if (rc) {
        return rc;
    }
    /* A finite timeout uses the generic wait timer. */
    if (timeout != TWEAK_WAIT_INFINITE) {
        t->wait.has_timeout = 1;
        t->wait.start = timer_ticks();
        t->wait.ticks = timeout;
    }
    *blocked = 1;
    return 0;
}

/* Synchronous RAM I/O presented as an asynchronous submit: the transfer
 * runs now and a completion record is posted. A future latency-bearing
 * backend would queue the request and post on completion; the request id
 * and the cancel entry point are that groundwork. */
static u64 g_io_request_id = 1;

static i64 sys_io_submit(Process *p, u64 reqptr) {
    TweakIoRequest r;
    if (copy_from_user(p->cr3, &r, reqptr, sizeof(r)) != 0) {
        return -TWEAK_ERR_FAULT;
    }
    if (r.size != sizeof(r) || r.version != TWEAK_IO_REQUEST_VERSION || r.flags != 0) {
        return -TWEAK_ERR_INVAL;
    }
    if (r.op != TWEAK_IO_READ && r.op != TWEAK_IO_WRITE) {
        return -TWEAK_ERR_INVAL;
    }
    HandleEnt fe, ce;
    int rc = lookup(p, r.file, HANDLE_FILE, r.op == TWEAK_IO_WRITE ? HANDLE_RIGHT_WRITE : HANDLE_RIGHT_READ, &fe);
    if (rc) {
        return rc;
    }
    rc = lookup(p, r.completion, HANDLE_COMPLETION, HANDLE_RIGHT_SIGNAL, &ce);
    if (rc) {
        return rc;
    }
    if (r.length && user_span_ok(r.buffer, r.length) != 0) {
        return -TWEAK_ERR_FAULT;
    }
    KCompletion *c = comp_of(&ce);
    /* Reserve the completion slot before doing the work so a successful
     * transfer can always report (no lost completion). */
    if (c->count >= COMPLETION_Q) {
        return -TWEAK_ERR_AGAIN;
    }
    u64 rid = g_io_request_id++;
    i64 status = r.op == TWEAK_IO_WRITE ? file_write(file_of(&fe), p->cr3, r.buffer, r.length, r.offset)
                                        : file_read(file_of(&fe), p->cr3, r.buffer, r.length, r.offset);
    if (completion_post(c, r.key, status, rid) != 0) {
        panic("reserved completion slot vanished");
    }
    return (i64)rid;
}

static i64 sys_io_cancel(Process *p, i64 id, u64 request_id) {
    HandleEnt e;
    int rc = lookup(p, id, HANDLE_COMPLETION, HANDLE_RIGHT_SIGNAL, &e);
    if (rc) {
        return rc;
    }
    (void)request_id;
    /* The only backend completes synchronously, so a submitted request is
     * always already complete: nothing is cancellable. The entry point is
     * the groundwork for a latency-bearing backend. */
    return -TWEAK_ERR_STATE;
}

/* -------------------------------------------------------------- dispatch */

/* ------------------------------------------------------- M7: storage */

static i64 sys_volume_info(Process *p, u64 index, u64 ptr, u64 size) {
    if (size < sizeof(TweakVolumeInfo)) {
        return -TWEAK_ERR_INVAL;
    }
    Volume *v = index <= 0xFFFFFFFFull ? volume_get((u32)index) : 0;
    if (!v) {
        return -TWEAK_ERR_NOENT;
    }
    /* A caller with room for it also gets the free bytes (0 on FAT). */
    struct {
        TweakVolumeInfo v;
        u64 free_bytes;
    } out;
    tweak_memset(&out, 0, sizeof(out));
    const u64 n = size >= sizeof(out) ? sizeof(out) : sizeof(TweakVolumeInfo);
    TweakVolumeInfo info;
    tweak_memset(&info, 0, sizeof(info));
    info.size = (u32)n;
    info.version = TWEAK_VOLUME_VERSION;
    if (v->kind == VOL_TFS) {
        info.fs_type = TWEAK_FS_TWEAKFS;
        info.flags = volume_writable(v) ? 0 : TWEAK_VOLUME_READONLY;
        info.sectors = v->tfs->blocks * TFS_SECTORS_PER_BLOCK;
        info.cluster_bytes = TFS_BLOCK;
        out.free_bytes = v->tfs->committed.free_blocks * TFS_BLOCK;
        tweak_strcpy(info.label, v->tfs->sb.label, sizeof(info.label));
    } else {
        info.fs_type = v->fat.type;
        info.flags = TWEAK_VOLUME_READONLY;
        info.sectors = v->fat.sectors;
        info.cluster_bytes = (u64)v->fat.spc * FAT_SECTOR;
        tweak_strcpy(info.label, v->fat.label, sizeof(info.label));
    }
    info.device = v->dev_index;
    info.partition = v->part.index;
    out.v = info;
    return copy_to_user(p->cr3, ptr, &out, n) ? -TWEAK_ERR_FAULT : 0;
}

/* Copies a path (0..TWEAK_FS_PATH_MAX bytes, no NUL) into buf. */
static int fs_copy_path(Process *p, u64 ptr, u64 len, char *buf, int allow_empty) {
    if ((len == 0 && !allow_empty) || len > TWEAK_FS_PATH_MAX) {
        return -TWEAK_ERR_INVAL;
    }
    if (len && copy_from_user(p->cr3, buf, ptr, len) != 0) {
        return -TWEAK_ERR_FAULT;
    }
    for (u64 i = 0; i < len; i++) {
        if (buf[i] == 0) {
            return -TWEAK_ERR_INVAL;
        }
    }
    buf[len] = 0;
    return 0;
}

static i64 sys_fs_open(Process *p, u64 volume, u64 ptr, u64 len, u64 flags) {
    char path[TWEAK_FS_PATH_MAX + 1];
    if (flags > 0xF || volume > 0xFFFFFFFFull) {
        return -TWEAK_ERR_INVAL;
    }
    int rc = fs_copy_path(p, ptr, len, path, 0);
    if (rc) {
        return rc;
    }
    if (handle_reserve(&p->handles, 1) != 0) {
        return -TWEAK_ERR_NOMEM;
    }
    int err = 0;
    KFile *f = file_open_volume((u32)volume, path, len, (u32)flags, &err);
    if (!f) {
        return err;
    }
    return publish(p, HANDLE_FILE, &f->obj, 0,
                   HANDLE_RIGHT_READ | HANDLE_RIGHT_QUERY | ((flags & TWEAK_OPEN_WRITE) ? HANDLE_RIGHT_WRITE : 0));
}

static i64 sys_fs_readdir(Process *p, u64 volume, u64 ptr, u64 len, u64 index, u64 buf, u64 size) {
    char path[TWEAK_FS_PATH_MAX + 1];
    int by_cookie = (index & TWEAK_READDIR_COOKIE) != 0;
    index &= ~TWEAK_READDIR_COOKIE;
    if (size < TWEAK_DIRENT_V1_SIZE || index > 0xFFFFFFFFull) {
        return -TWEAK_ERR_INVAL;
    }
    u64 out_size = size >= sizeof(TweakDirEntry) ? sizeof(TweakDirEntry) : TWEAK_DIRENT_V1_SIZE;
    Volume *v = volume <= 0xFFFFFFFFull ? volume_get((u32)volume) : 0;
    if (!v) {
        return -TWEAK_ERR_NOENT;
    }
    int rc = fs_copy_path(p, ptr, len, path, 1);
    if (rc) {
        return rc;
    }
    TweakDirEntry ent;
    tweak_memset(&ent, 0, sizeof(ent));
    if (v->kind == VOL_TFS) {
        TfsStat dst, st;
        rc = tfs_lookup(v->tfs, path, len, &dst);
        if (rc == 0 && dst.type != TFS_DIR) {
            rc = TFS_E_NOTDIR;
        }
        u32 next = 0; /* index mode: no cookie */
        if (rc == 0) {
            rc = by_cookie ? tfs_readdir_cookie(v->tfs, dst.ino, (u32)index, &st, ent.name, sizeof(ent.name), &next)
                           : tfs_readdir(v->tfs, dst.ino, (u32)index, &st, ent.name, sizeof(ent.name));
        }
        if (rc < 0) {
            return volume_tfs_errno(rc);
        }
        if (rc == 0) {
            return 0;
        }
        ent.size = (u32)out_size;
        ent.attr = st.type == TFS_DIR ? TWEAK_FATTR_DIRECTORY : TWEAK_FATTR_ARCHIVE;
        ent.file_size = st.size;
        ent.cookie = next;
        return copy_to_user(p->cr3, buf, &ent, out_size) ? -TWEAK_ERR_FAULT : 1;
    }
    FatNode dir;
    rc = fat_lookup(&v->fat, path, len, &dir);
    if (rc != FAT_OK) {
        return volume_errno(rc);
    }
    if (!dir.is_dir) {
        return -TWEAK_ERR_INVAL;
    }
    FatNode node;
    rc = fat_readdir(&v->fat, &dir, (u32)index, &node, ent.name, sizeof(ent.name));
    if (rc < 0) {
        return volume_errno(rc);
    }
    if (rc == 0) {
        return 0;
    }
    /* FAT volumes are read-only here, so nothing moves: a cookie is an index + 1. */
    ent.size = (u32)out_size;
    ent.attr = node.attr;
    ent.file_size = node.size;
    ent.cookie = index + 1;
    return copy_to_user(p->cr3, buf, &ent, out_size) ? -TWEAK_ERR_FAULT : 1;
}

/* ------------------------------------------------- M9: TweakFS writes */

static int tfs_busy(void *ctx, u32 ino) {
    return file_tfs_open((u32)(uptr)ctx, ino);
}

/* The writable TweakFS volume named by `volume`, or an error. */
static int tfs_volume(u64 volume, Volume **out) {
    Volume *v = volume <= 0xFFFFFFFFull ? volume_get((u32)volume) : 0;
    if (!v) {
        return -TWEAK_ERR_NOENT;
    }
    if (!volume_writable(v)) {
        return -TWEAK_ERR_PERM;
    }
    *out = v;
    return 0;
}

static i64 sys_fs_mkdir(Process *p, u64 volume, u64 ptr, u64 len) {
    char path[TWEAK_FS_PATH_MAX + 1];
    Volume *v;
    int rc = tfs_volume(volume, &v);
    if (rc == 0) {
        rc = fs_copy_path(p, ptr, len, path, 0);
    }
    if (rc) {
        return rc;
    }
    TfsStat st;
    rc = tfs_create(v->tfs, path, len, TFS_DIR, 1, &st);
    return rc ? volume_tfs_errno(rc) : 0;
}

static i64 sys_fs_remove(Process *p, u64 volume, u64 ptr, u64 len) {
    char path[TWEAK_FS_PATH_MAX + 1];
    Volume *v;
    int rc = tfs_volume(volume, &v);
    if (rc == 0) {
        rc = fs_copy_path(p, ptr, len, path, 0);
    }
    if (rc) {
        return rc;
    }
    rc = tfs_remove(v->tfs, path, len, tfs_busy, (void *)(uptr)volume);
    return rc ? volume_tfs_errno(rc) : 0;
}

static i64 sys_fs_rename(Process *p, u64 volume, u64 from, u64 flen, u64 to, u64 tlen) {
    char a[TWEAK_FS_PATH_MAX + 1];
    char b[TWEAK_FS_PATH_MAX + 1];
    Volume *v;
    int rc = tfs_volume(volume, &v);
    if (rc == 0) {
        rc = fs_copy_path(p, from, flen, a, 0);
    }
    if (rc == 0) {
        rc = fs_copy_path(p, to, tlen, b, 0);
    }
    if (rc) {
        return rc;
    }
    rc = tfs_rename(v->tfs, a, flen, b, tlen, tfs_busy, (void *)(uptr)volume);
    return rc ? volume_tfs_errno(rc) : 0;
}

static i64 sys_file_set_size(Process *p, i64 id, u64 size) {
    HandleEnt e;
    int rc = lookup(p, id, HANDLE_FILE, HANDLE_RIGHT_WRITE, &e);
    if (rc) {
        return rc;
    }
    if (size > (1ULL << 40)) {
        return -TWEAK_ERR_INVAL;
    }
    return file_set_size(file_of(&e), size);
}

static i64 sys_fs_stat(Process *p, u64 volume, u64 ptr, u64 len, u64 buf, u64 size) {
    char path[TWEAK_FS_PATH_MAX + 1];
    if (size < sizeof(TweakStat)) {
        return -TWEAK_ERR_INVAL;
    }
    Volume *v = volume <= 0xFFFFFFFFull ? volume_get((u32)volume) : 0;
    if (!v) {
        return -TWEAK_ERR_NOENT;
    }
    int rc = fs_copy_path(p, ptr, len, path, 1);
    if (rc) {
        return rc;
    }
    TweakStat st;
    tweak_memset(&st, 0, sizeof(st));
    st.size = sizeof(st);
    if (v->kind == VOL_TFS) {
        TfsStat ts;
        rc = tfs_lookup(v->tfs, path, len, &ts);
        if (rc) {
            return volume_tfs_errno(rc);
        }
        st.type = ts.type;
        st.bytes = ts.size;
        st.mtime = ts.mtime;
        st.id = ts.ino;
    } else {
        FatNode n;
        rc = fat_lookup(&v->fat, path, len, &n);
        if (rc) {
            return volume_errno(rc);
        }
        st.type = n.is_dir ? 2 : 1;
        st.bytes = n.size;
        st.id = n.first_cluster;
    }
    return copy_to_user(p->cr3, buf, &st, sizeof(st)) ? -TWEAK_ERR_FAULT : 0;
}

/* ---------------------------------------------- M10: TweakFS snapshots */

/* M11: the running boot is good; ends a trial. 1 if one ran, else 0. */
static i64 sys_fs_boot_confirm(u64 volume) {
    Volume *v = volume <= 0xFFFFFFFFull ? volume_get((u32)volume) : 0;
    if (!v) {
        return -TWEAK_ERR_NOENT;
    }
    if (v->kind != VOL_TFS || !v->tfs->sb.trial_snap) {
        return 0;
    }
    if (!volume_writable(v)) {
        return -TWEAK_ERR_PERM;
    }
    int rc = tfs_boot_confirm(v->tfs);
    if (rc < 0) {
        return volume_tfs_errno(rc);
    }
    klog("tfs: volume %u boot confirmed, trial ended\n", (unsigned)volume);
    return 1;
}

static i64 sys_fs_snapshot_create(Process *p, u64 volume, u64 ptr, u64 len) {
    char name[TWEAK_FS_PATH_MAX + 1];
    Volume *v;
    int rc = tfs_volume(volume, &v);
    if (rc == 0) {
        rc = fs_copy_path(p, ptr, len, name, 0);
    }
    if (rc) {
        return rc;
    }
    u64 id = 0;
    rc = tfs_snap_create(v->tfs, name, len, &id);
    if (rc) {
        return volume_tfs_errno(rc);
    }
    klog("tfs: volume %u snapshot %u \"%s\"\n", (unsigned)volume, (unsigned)id, name);
    return (i64)id;
}

static i64 sys_fs_snapshot_list(Process *p, u64 volume, u64 index, u64 buf, u64 size) {
    if (size < sizeof(TweakSnapshot) || index > 0xFFFFFFFFull) {
        return -TWEAK_ERR_INVAL;
    }
    Volume *v = volume <= 0xFFFFFFFFull ? volume_get((u32)volume) : 0;
    if (!v) {
        return -TWEAK_ERR_NOENT;
    }
    if (v->kind != VOL_TFS) {
        return 0; /* FAT has none */
    }
    TfsSnapInfo si;
    int rc = tfs_snap_list(v->tfs, (u32)index, &si);
    if (rc <= 0) {
        return rc ? volume_tfs_errno(rc) : 0;
    }
    TweakSnapshot out;
    tweak_memset(&out, 0, sizeof(out));
    out.size = sizeof(out);
    out.flags = (si.scheduled ? TWEAK_SNAPSHOT_SCHEDULED : 0) |
                (si.trial ? TWEAK_SNAPSHOT_TRIAL | (si.trial_left << 8) : 0);
    out.id = si.id;
    out.generation = si.generation;
    out.time = si.time;
    out.blocks = si.blocks;
    tweak_memcpy(out.name, si.name, sizeof(out.name));
    out.name[sizeof(out.name) - 1] = 0;
    return copy_to_user(p->cr3, buf, &out, sizeof(out)) ? -TWEAK_ERR_FAULT : 1;
}

static i64 sys_fs_snapshot_delete(u64 volume, u64 id) {
    Volume *v;
    int rc = tfs_volume(volume, &v);
    if (rc) {
        return rc;
    }
    rc = id ? tfs_snap_delete(v->tfs, id) : TFS_E_NOENT;
    return rc ? volume_tfs_errno(rc) : 0;
}

static i64 sys_fs_snapshot_rollback(u64 volume, u64 id, u64 flags, u64 boots) {
    if ((flags & ~(u64)(TWEAK_ROLLBACK_AT_BOOT | TWEAK_ROLLBACK_TRIAL)) ||
        flags == (TWEAK_ROLLBACK_AT_BOOT | TWEAK_ROLLBACK_TRIAL) ||
        ((flags & TWEAK_ROLLBACK_TRIAL) && id && (boots == 0 || boots > TWEAK_TRIAL_MAX))) {
        return -TWEAK_ERR_INVAL;
    }
    Volume *v;
    int rc = tfs_volume(volume, &v);
    if (rc) {
        return rc;
    }
    if (flags & TWEAK_ROLLBACK_TRIAL) {
        rc = tfs_snap_trial(v->tfs, id, (u32)boots);
        if (rc == 0 && id) {
            klog("tfs: volume %u trial armed, fallback snapshot %u within %u boots\n", (unsigned)volume, (unsigned)id,
                 (unsigned)boots);
        }
        return rc ? volume_tfs_errno(rc) : 0;
    }
    if (flags & TWEAK_ROLLBACK_AT_BOOT) {
        rc = tfs_snap_schedule(v->tfs, id);
        return rc ? volume_tfs_errno(rc) : 0;
    }
    /* Open files name inodes of the tree being replaced. */
    if (!id) {
        return -TWEAK_ERR_NOENT;
    }
    if (file_tfs_open((u32)volume, 0)) {
        return -TWEAK_ERR_STATE;
    }
    rc = tfs_snap_rollback(v->tfs, id);
    if (rc) {
        return volume_tfs_errno(rc);
    }
    klog("tfs: volume %u rolled back to snapshot %u\n", (unsigned)volume, (unsigned)id);
    return 0;
}

/* ------------------------------------------------------- M7: PE images */

static int image_lookup(Process *p, i64 id, u32 rights, Section **out) {
    HandleEnt e;
    int rc = lookup(p, id, HANDLE_SECTION, rights, &e);
    if (rc) {
        return rc;
    }
    Section *s = e.obj;
    if (!s->pe) {
        return -TWEAK_ERR_INVAL; /* an ordinary section, not a PE image */
    }
    *out = s;
    return 0;
}

static i64 sys_image_create(Process *p, i64 id) {
    HandleEnt e;
    int rc = lookup(p, id, HANDLE_FILE, HANDLE_RIGHT_READ, &e);
    if (rc) {
        return rc;
    }
    if (handle_reserve(&p->handles, 1) != 0) {
        return -TWEAK_ERR_NOMEM;
    }
    int err = 0;
    Section *s = image_create(file_of(&e), &err);
    if (!s) {
        return err;
    }
    return publish(p, HANDLE_SECTION, &s->obj, s->pe->size_of_image,
                   HANDLE_RIGHT_READ | HANDLE_RIGHT_EXEC | HANDLE_RIGHT_QUERY);
}

static i64 sys_image_query(Process *p, i64 id, u64 ptr, u64 size) {
    if (size < sizeof(TweakImageInfo)) {
        return -TWEAK_ERR_INVAL;
    }
    Section *s = 0;
    int rc = image_lookup(p, id, HANDLE_RIGHT_QUERY, &s);
    if (rc) {
        return rc;
    }
    TweakImageInfo info;
    image_info(s, &info);
    return copy_to_user(p->cr3, ptr, &info, sizeof(info)) ? -TWEAK_ERR_FAULT : 0;
}

static i64 sys_image_map(Process *p, i64 id, u64 base, u64 flags) {
    if (flags != 0) {
        return -TWEAK_ERR_INVAL;
    }
    Section *s = 0;
    int rc = image_lookup(p, id, HANDLE_RIGHT_READ | HANDLE_RIGHT_EXEC, &s);
    if (rc) {
        return rc;
    }
    u64 at = 0;
    rc = vm_map_image(&p->vm, s, base, &at);
    return rc ? rc : (i64)at;
}

/* Links a new child to its creator and returns the creator's process handle
 * (WAIT, QUERY, MANAGE). A child that cannot get a handle is torn down
 * without running. handle_reserve(parent, 1) must already have succeeded. */
static i64 adopt_child(Process *parent, Process *child) {
    child->parent_slot = proc_index(parent);
    child->parent_pid = parent->pid;
    child->origin_pid = parent->pid;
    i64 hid = -1;
    if (kobj_ref(&child->obj) == 0) {
        hid = handle_install(&parent->handles, HANDLE_PROC, (u64)proc_index(child), child->pid, &child->obj,
                             HANDLE_RIGHT_WAIT | HANDLE_RIGHT_QUERY | HANDLE_RIGHT_MANAGE);
        if (hid < 0) {
            kobj_unref(&child->obj);
        }
    }
    if (hid < 0) {
        child->spawned = 0;
        process_kill(child, -1, TWEAK_EXIT_KILLED, 0);
        return -TWEAK_ERR_NOMEM;
    }
    return hid;
}

static i64 sys_process_create_image(Process *parent, i64 id, u64 ptr, u64 len, i64 loader, u64 flags) {
    if (flags != 0 || len == 0 || len >= 16) {
        return -TWEAK_ERR_INVAL;
    }
    char name[16];
    if (copy_from_user(parent->cr3, name, ptr, len) != 0) {
        return -TWEAK_ERR_FAULT;
    }
    for (u64 i = 0; i < len; i++) {
        if (!name[i]) {
            return -TWEAK_ERR_INVAL;
        }
    }
    name[len] = 0;
    Section *exe = 0;
    Section *ldr = 0;
    int rc = image_lookup(parent, id, HANDLE_RIGHT_READ | HANDLE_RIGHT_EXEC, &exe);
    if (rc == 0 && loader) {
        rc = image_lookup(parent, loader, HANDLE_RIGHT_READ | HANDLE_RIGHT_EXEC, &ldr);
    }
    if (rc) {
        return rc;
    }
    if ((exe->pe->characteristics & PE_FILE_DLL) || exe->pe->entry_rva == 0 || (ldr && ldr->pe->entry_rva == 0)) {
        return -TWEAK_ERR_INVAL;
    }
    /* Imports and TLS need a user-mode loader; the kernel resolves neither. */
    if (!ldr && (exe->pe->dir[PE_DIR_IMPORT].size || exe->pe->dir[PE_DIR_TLS].size)) {
        return -TWEAK_ERR_STATE;
    }
    if (handle_reserve(&parent->handles, 1) != 0) {
        return -TWEAK_ERR_NOMEM;
    }
    int err = 0;
    Process *child = proc_create_image(name, exe, ldr, &err);
    if (!child) {
        return err;
    }
    return adopt_child(parent, child);
}

/* --------------------------------------------- M8: native processes */

static u32 count_nuls(const u8 *b, u64 len) {
    u32 n = 0;
    for (u64 i = 0; i < len; i++) {
        n += b[i] == 0;
    }
    return n;
}

static int string_block_ok(const u8 *b, u64 len) {
    return len == 0 || (b[len - 1] == 0 && count_nuls(b, len) <= TWEAK_SPAWN_ARGS_MAX);
}

static i64 sys_process_spawn(Process *parent, i64 file, u64 ptr, u64 size) {
    TweakSpawn req;
    if (size < sizeof(req)) {
        return -TWEAK_ERR_INVAL;
    }
    if (copy_from_user(parent->cr3, &req, ptr, sizeof(req)) != 0) {
        return -TWEAK_ERR_FAULT;
    }
    if (req.size < sizeof(req) || req.version != TWEAK_SPAWN_VERSION || req.flags != 0 ||
        req.nhandles > TWEAK_SPAWN_HANDLES || req.args_len > TWEAK_SPAWN_STRINGS_MAX ||
        req.env_len > TWEAK_SPAWN_STRINGS_MAX - req.args_len) {
        return -TWEAK_ERR_INVAL;
    }
    char name[16];
    u32 nlen = 0;
    while (nlen < sizeof(req.name) && req.name[nlen]) {
        if (req.name[nlen] < 0x20 || req.name[nlen] > 0x7E) {
            return -TWEAK_ERR_INVAL;
        }
        name[nlen] = req.name[nlen];
        nlen++;
    }
    if (nlen == 0 || nlen >= sizeof(name)) {
        return -TWEAK_ERR_INVAL;
    }
    name[nlen] = 0;
    HandleEnt fe;
    int rc = lookup(parent, file, HANDLE_FILE, HANDLE_RIGHT_READ, &fe);
    if (rc) {
        return rc;
    }
    /* Validate every inherited handle before creating anything. */
    HandleEnt hs[TWEAK_SPAWN_HANDLES];
    for (u32 i = 0; i < req.nhandles; i++) {
        if (req.handles[i] == 0) {
            hs[i].type = HANDLE_NONE; /* an empty slot: the child sees id 0 */
            continue;
        }
        if (handle_get(&parent->handles, req.handles[i], &hs[i]) || hs[i].type == HANDLE_MAP) {
            return -TWEAK_ERR_BADH;
        }
        u32 want = req.rights[i] ? req.rights[i] : hs[i].flags;
        if (want & ~hs[i].flags) {
            return -TWEAK_ERR_PERM;
        }
        hs[i].flags = want;
    }
    u64 slen = req.args_len + req.env_len;
    u8 *strs = kmalloc(slen ? slen : 1);
    if (!strs) {
        return -TWEAK_ERR_NOMEM;
    }
    if ((req.args_len && copy_from_user(parent->cr3, strs, req.args, req.args_len) != 0) ||
        (req.env_len && copy_from_user(parent->cr3, strs + req.args_len, req.env, req.env_len) != 0)) {
        kfree(strs);
        return -TWEAK_ERR_FAULT;
    }
    if (!string_block_ok(strs, req.args_len) || !string_block_ok(strs + req.args_len, req.env_len)) {
        kfree(strs);
        return -TWEAK_ERR_INVAL;
    }
    if (handle_reserve(&parent->handles, 1) != 0) {
        kfree(strs);
        return -TWEAK_ERR_NOMEM;
    }
    int err = 0;
    Process *child = proc_create_elf(name, file_of(&fe), &err);
    if (!child) {
        kfree(strs);
        return err;
    }
    i64 ids[TWEAK_SPAWN_HANDLES];
    int ok = 1;
    for (u32 i = 0; i < req.nhandles && ok; i++) {
        if (hs[i].type == HANDLE_NONE) {
            ids[i] = 0;
            continue;
        }
        ok = handle_take_ref(&hs[i]) == 0;
        if (ok) {
            ids[i] = handle_install(&child->handles, hs[i].type, hs[i].base, hs[i].length, hs[i].obj, hs[i].flags);
            if (ids[i] < 0) {
                handle_drop_ref(&hs[i]);
                ok = 0;
            }
        }
    }
    if (ok) {
        ok = proc_write_startup(child, strs, req.args_len, strs + req.args_len, req.env_len, ids, req.nhandles) == 0;
    }
    kfree(strs);
    if (!ok) {
        child->spawned = 0;
        process_kill(child, -1, TWEAK_EXIT_KILLED, 0);
        return -TWEAK_ERR_NOMEM;
    }
    return adopt_child(parent, child);
}

/* ------------------------------------- M8: pipes, keyboard, display */

static i64 sys_pipe_create(Process *p, u64 out) {
    if (user_span_ok(out, 16) != 0 || arch_user_accessible(p->cr3, out, 16, 1) != 0) {
        return -TWEAK_ERR_FAULT;
    }
    if (handle_reserve(&p->handles, 2) != 0) {
        return -TWEAK_ERR_NOMEM;
    }
    KPipeEnd *rd = 0;
    KPipeEnd *wr = 0;
    int rc = pipe_create(&rd, &wr);
    if (rc) {
        return rc;
    }
    i64 ids[2];
    ids[0] = handle_install(&p->handles, HANDLE_PIPE, 0, 0, &rd->obj,
                            HANDLE_RIGHT_READ | HANDLE_RIGHT_WAIT | HANDLE_RIGHT_QUERY);
    if (ids[0] < 0) {
        kobj_unref(&rd->obj);
        kobj_unref(&wr->obj);
        return -TWEAK_ERR_NOMEM;
    }
    ids[1] = handle_install(&p->handles, HANDLE_PIPE, 1, 0, &wr->obj,
                            HANDLE_RIGHT_WRITE | HANDLE_RIGHT_WAIT | HANDLE_RIGHT_QUERY);
    if (ids[1] < 0) {
        proc_handle_close(p, ids[0]);
        kobj_unref(&wr->obj);
        return -TWEAK_ERR_NOMEM;
    }
    if (copy_to_user(p->cr3, out, ids, sizeof(ids)) != 0) {
        proc_handle_close(p, ids[0]);
        proc_handle_close(p, ids[1]);
        return -TWEAK_ERR_FAULT;
    }
    return 0;
}

static i64 sys_pipe_rw(Process *p, i64 id, u64 user, u64 len, int write) {
    HandleEnt e;
    int rc = lookup(p, id, HANDLE_PIPE, write ? HANDLE_RIGHT_WRITE : HANDLE_RIGHT_READ, &e);
    if (rc) {
        return rc;
    }
    if (len > TWEAK_PIPE_BYTES) {
        len = TWEAK_PIPE_BYTES;
    }
    if (len && user_span_ok(user, len) != 0) {
        return -TWEAK_ERR_FAULT;
    }
    KPipeEnd *pe = e.obj;
    return write ? pipe_write(pe, p->cr3, user, len) : pipe_read(pe, p->cr3, user, len);
}

static i64 sys_input_open(Process *p, u64 device) {
    KObject *q = device <= 0xFFFFFFFFull ? input_object((u32)device) : 0;
    if (!q) {
        return -TWEAK_ERR_NOENT;
    }
    if (handle_reserve(&p->handles, 1) != 0 || kobj_ref(q) != 0) {
        return -TWEAK_ERR_NOMEM;
    }
    return publish(p, HANDLE_INPUT, q, 0, HANDLE_RIGHT_READ | HANDLE_RIGHT_WAIT);
}

static i64 sys_input_read(Process *p, i64 id, u64 user, u64 max) {
    HandleEnt e;
    int rc = lookup(p, id, HANDLE_INPUT, HANDLE_RIGHT_READ, &e);
    if (rc) {
        return rc;
    }
    if (max == 0 || max > INPUT_QUEUE) {
        return -TWEAK_ERR_INVAL;
    }
    u64 size = input_event_size(e.obj);
    if (user_span_ok(user, max * size) != 0 || arch_user_accessible(p->cr3, user, max * size, 1) != 0) {
        return -TWEAK_ERR_FAULT;
    }
    return input_read(e.obj, p->cr3, user, max);
}

static i64 sys_display_info(Process *p, u64 ptr, u64 size) {
    if (size < sizeof(TweakDisplayInfo)) {
        return -TWEAK_ERR_INVAL;
    }
    TweakDisplayInfo info;
    int rc = display_info(&info);
    if (rc) {
        return rc;
    }
    return copy_to_user(p->cr3, ptr, &info, sizeof(info)) ? -TWEAK_ERR_FAULT : 0;
}

static i64 sys_display_map(Process *p, u64 flags) {
    if (flags != 0) {
        return -TWEAK_ERR_INVAL;
    }
    u64 at = 0;
    int rc = display_map(p, &at);
    return rc ? rc : (i64)at;
}

static InterruptFrame *end_process(Process *p, InterruptFrame *frame, u64 num, i64 status, u32 reason) {
    accept_exit_call(p, num, status);
    process_kill(p, status, reason, 0);
    accept_check();
    return sched_switch(frame, 0);
}

static InterruptFrame *syscall_dispatch_inner(InterruptFrame *frame) {
    Thread *t = thread_current();
    if (!t || t->state != PROC_RUNNING) {
        panic("syscall without a running thread");
    }
    sched_kernel_entry();
    Process *p = t->proc;
    accept_syscall_enter(proc_index(p));
    u64 num = frame->rax;
    u64 a0 = frame->rdi, a1 = frame->rsi, a2 = frame->rdx;
    u64 a3 = frame->r10, a4 = frame->r8, a5 = frame->r9;
    if (num == TWEAK_SYS_EXIT) {
        return end_process(p, frame, num, (i64)(int)a0, TWEAK_EXIT_NORMAL);
    }
    if (num == TWEAK_SYS_THREAD_EXIT) {
        if (p->nthreads <= 1) {
            return end_process(p, frame, num, (i64)(int)a0, TWEAK_EXIT_NORMAL);
        }
        thread_exit_current((i64)(int)a0);
        return sched_switch(frame, 0);
    }
    if (num == TWEAK_SYS_YIELD) {
        frame->rax = 0;
        accept_syscall_result(p, num, 0);
        accept_check();
        return sched_switch(frame, 1);
    }
    int blocked = 0;
    int restored = 0;
    i64 ret;
    switch (num) {
    case TWEAK_SYS_DEBUG:
        ret = sys_debug(p, a0, a1);
        break;
    case TWEAK_SYS_MAP:
        ret = sys_map(p, a0);
        break;
    case TWEAK_SYS_HANDLE:
        ret = sys_handle(p, a0);
        break;
    case TWEAK_SYS_TICKS:
        ret = (i64)(timer_now_ns() / 10000000ull); /* one time base with CLOCK_NS */
        break;
    case TWEAK_SYS_CLOCK_NS:
        ret = (i64)timer_now_ns();
        break;
    case TWEAK_SYS_SLEEP:
        if (a0 > 1000) {
            ret = -TWEAK_ERR_INVAL;
        } else if (a0 == 0) {
            ret = 0;
        } else {
            wait_sleep(t, frame, a0);
            blocked = 1;
            ret = 0;
        }
        break;
    case TWEAK_SYS_SPAWN:
        ret = sys_spawn(p, a0, a1, a2);
        break;
    case TWEAK_SYS_WAIT:
        ret = sys_wait(t, frame, (i64)a0, &blocked);
        break;
    case TWEAK_SYS_ANON:
        ret = sys_anon(p, a0, a1);
        break;
    case TWEAK_SYS_UNMAP:
        ret = sys_unmap(p, (i64)a0);
        break;
    case TWEAK_SYS_PORT:
        ret = sys_port(p);
        break;
    case TWEAK_SYS_SEND:
        ret = sys_send(p, (i64)a0, a1, a2);
        break;
    case TWEAK_SYS_RECV:
        ret = sys_recv(t, frame, (i64)a0, a1, a2, &blocked);
        break;
    case TWEAK_SYS_ABI:
        ret = TWEAK_ABI_VERSION;
        break;
    case TWEAK_SYS_INHERIT:
        ret = p->inherit_id;
        break;
    case TWEAK_SYS_CLOSE:
        ret = sys_close(p, (i64)a0);
        break;
    case TWEAK_SYS_PROTECT:
        ret = sys_protect(p, (i64)a0, a1);
        break;
    case TWEAK_SYS_DUP_PORT:
        ret = dup_into(p, (i64)a0, a1, p, HANDLE_PORT);
        break;
    case TWEAK_SYS_THREAD_CREATE:
        ret = sys_thread_create(p, a0, a1, a2, a3, a4, a5);
        break;
    case TWEAK_SYS_THREAD_SELF:
        ret = (i64)t->tid;
        break;
    case TWEAK_SYS_TLS_SET:
        ret = sys_tls_set(t, a0, a1);
        break;
    case TWEAK_SYS_TLS_GET:
        ret = sys_tls_get(t, a0);
        break;
    case TWEAK_SYS_WAIT_ONE: {
        i64 id = (i64)a0;
        ret = sys_wait_any(t, frame, &id, 1, a1, 0, 0, &blocked);
        break;
    }
    case TWEAK_SYS_WAIT_ANY: {
        i64 ids[TWEAK_WAIT_MAX];
        if (a1 == 0 || a1 > TWEAK_WAIT_MAX) {
            ret = -TWEAK_ERR_INVAL;
        } else if (copy_from_user(p->cr3, ids, a0, a1 * sizeof(i64)) != 0) {
            ret = -TWEAK_ERR_FAULT;
        } else {
            ret = sys_wait_any(t, frame, ids, a1, a2, 0, 0, &blocked);
        }
        break;
    }
    case TWEAK_SYS_EVENT_CREATE:
        ret = sys_event_create(p, a0);
        break;
    case TWEAK_SYS_EVENT_SET:
        ret = sys_event_op(p, (i64)a0, 1);
        break;
    case TWEAK_SYS_EVENT_RESET:
        ret = sys_event_op(p, (i64)a0, 0);
        break;
    case TWEAK_SYS_SEM_CREATE:
        ret = sys_sem_create(p, a0, a1);
        break;
    case TWEAK_SYS_SEM_RELEASE:
        ret = sys_sem_release(p, (i64)a0, a1);
        break;
    case TWEAK_SYS_HANDLE_DUP:
        ret = sys_handle_dup(p, (i64)a0, a1, (i64)a2);
        break;
    case TWEAK_SYS_HANDLE_INFO:
        ret = sys_handle_info(p, (i64)a0);
        break;
    case TWEAK_SYS_HANDLE_DUP_FROM:
        ret = sys_handle_dup_from(p, (i64)a0, (i64)a1, a2);
        break;
    case TWEAK_SYS_EXIT_INFO:
        ret = sys_exit_info(p, (i64)a0, a1, a2);
        break;
    case TWEAK_SYS_PROCESS_SELF:
        ret = (i64)p->pid;
        break;
    case TWEAK_SYS_PROCESS_TERMINATE: {
        HandleEnt e;
        ret = lookup(p, (i64)a0, HANDLE_PROC, HANDLE_RIGHT_MANAGE, &e);
        if (ret == 0) {
            Process *target = e.obj;
            if (a2 & ~(u64)TWEAK_TERMINATE_TREE) {
                ret = -TWEAK_ERR_INVAL;
            } else if (target->state != PSTATE_LIVE) {
                /* A finished job's leftovers can still be ended by tree. */
                if (a2 & TWEAK_TERMINATE_TREE) {
                    process_kill_descendants(target, (i64)(int)a1, p);
                } else {
                    ret = -TWEAK_ERR_STATE;
                }
            } else {
                if (a2 & TWEAK_TERMINATE_TREE) {
                    process_kill_descendants(target, (i64)(int)a1, p);
                }
                if (target == p) {
                    return end_process(p, frame, num, (i64)(int)a1, TWEAK_EXIT_KILLED);
                }
                process_kill(target, (i64)(int)a1, TWEAK_EXIT_KILLED, 0);
            }
        }
        break;
    }
    case TWEAK_SYS_VM_RESERVE: {
        u64 at = 0;
        ret = a2 > 0xFFFFFFFFULL || a3 > 0xFFFFFFFFULL ? -TWEAK_ERR_INVAL
                                                      : vm_reserve(&p->vm, a0, a1, (u32)a2, (u32)a3, &at);
        if (ret == 0) {
            ret = (i64)at;
        }
        break;
    }
    case TWEAK_SYS_VM_COMMIT:
        ret = a2 > 7 ? -TWEAK_ERR_INVAL : vm_commit(&p->vm, a0, a1, (u32)a2);
        break;
    case TWEAK_SYS_VM_DECOMMIT:
        ret = vm_decommit(&p->vm, a0, a1);
        break;
    case TWEAK_SYS_VM_RELEASE:
        ret = vm_release(&p->vm, a0);
        break;
    case TWEAK_SYS_VM_PROTECT: {
        u32 old = 0;
        ret = a2 > 7 ? -TWEAK_ERR_INVAL : vm_protect(&p->vm, a0, a1, (u32)a2, &old);
        if (ret == 0) {
            ret = old;
        }
        break;
    }
    case TWEAK_SYS_VM_QUERY: {
        TweakVmInfo info;
        if (a2 < sizeof(info)) {
            ret = -TWEAK_ERR_INVAL;
        } else {
            ret = vm_query(&p->vm, a0, &info);
            if (ret == 0 && copy_to_user(p->cr3, a1, &info, sizeof(info)) != 0) {
                ret = -TWEAK_ERR_FAULT;
            }
        }
        break;
    }
    case TWEAK_SYS_SECTION_CREATE:
        ret = sys_section_create(p, a0, a1);
        break;
    case TWEAK_SYS_SECTION_MAP:
        ret = sys_section_map(p, (i64)a0, a1, a2, a3, a4);
        break;
    case TWEAK_SYS_SECTION_UNMAP:
        ret = vm_unmap_section(&p->vm, a0);
        break;
    case TWEAK_SYS_EXC_HANDLER:
        ret = sys_exc_handler(p, a0);
        break;
    case TWEAK_SYS_EXC_RETURN:
        if (!t->in_exception) {
            ret = -TWEAK_ERR_STATE;
        } else if (a1 == TWEAK_EXC_TERMINATE) {
            process_kill(p, -1, TWEAK_EXIT_FAULT, 0);
            accept_check();
            return sched_switch(frame, 0);
        } else if (a1 != TWEAK_EXC_CONTINUE) {
            ret = -TWEAK_ERR_INVAL;
        } else {
            ret = exc_continue(t, frame, a0);
            restored = ret == 0;
        }
        break;
    case TWEAK_SYS_ABI_INFO:
        ret = sys_abi_info(a0);
        break;
    case TWEAK_SYS_MEM_INFO: {
        u64 m[3] = {pmm_usable_pages(), pmm_free_pages(), heap_committed() / TWEAK_PAGE_SIZE};
        ret = copy_to_user(p->cr3, a0, m, sizeof(m)) ? -TWEAK_ERR_FAULT : 0;
        break;
    }
    case TWEAK_SYS_HANDLE_LIMIT:
        ret = sys_handle_limit(p, a0);
        break;
    case TWEAK_SYS_WAIT_MULTIPLE: {
        i64 ids[TWEAK_WAIT_MAX];
        int alertable = (a3 & TWEAK_WAIT_ALERTABLE) != 0;
        if ((a1 == 0 && !alertable) || a1 > TWEAK_WAIT_MAX || (a3 & ~(u64)(TWEAK_WAIT_ALL | TWEAK_WAIT_ALERTABLE))) {
            ret = -TWEAK_ERR_INVAL;
        } else if (a1 && copy_from_user(p->cr3, ids, a0, a1 * sizeof(i64)) != 0) {
            ret = -TWEAK_ERR_FAULT;
        } else {
            ret = sys_wait_any(t, frame, ids, a1, a2, (a3 & TWEAK_WAIT_ALL) != 0, alertable, &blocked);
        }
        break;
    }
    case TWEAK_SYS_MUTEX_CREATE:
        ret = sys_mutex_create(t, a0);
        break;
    case TWEAK_SYS_MUTEX_RELEASE:
        ret = sys_mutex_release(t, (i64)a0);
        break;
    case TWEAK_SYS_THREAD_URGENT: {
        Thread *target = t;
        ret = a1 > 1 ? -TWEAK_ERR_INVAL : a0 ? thread_handle(p, (i64)a0, HANDLE_RIGHT_SUSPEND, &target) : 0;
        if (ret == 0) {
            ret = target->urgent;
            target->urgent = (u8)a1;
            target->urgent_ticks = 0;
        }
        break;
    }
    case TWEAK_SYS_THREAD_SUSPEND:
    case TWEAK_SYS_THREAD_RESUME: {
        Thread *target = 0;
        u32 prev = 0;
        ret = thread_handle(p, (i64)a0, HANDLE_RIGHT_SUSPEND, &target);
        if (ret == 0) {
            ret = num == TWEAK_SYS_THREAD_SUSPEND ? thread_suspend(target, &prev) : thread_resume(target, &prev);
        }
        if (ret == 0) {
            ret = prev;
            if (target == t && t->suspend) {
                /* Self-suspend takes effect now; RESUME from another thread
                 * returns here with the previous count in rax. */
                frame->rax = (u64)ret;
                accept_syscall_result(p, num, ret);
                return sched_switch(frame, 1);
            }
        }
        break;
    }
    case TWEAK_SYS_THREAD_TERMINATE: {
        Thread *target = 0;
        ret = thread_handle(p, (i64)a0, HANDLE_RIGHT_MANAGE, &target);
        if (ret == 0 && !thread_live(target)) {
            ret = -TWEAK_ERR_STATE;
        } else if (ret == 0) {
            i64 status = (i64)(int)a1;
            if (target == t) {
                if (p->nthreads <= 1) {
                    return end_process(p, frame, num, status, TWEAK_EXIT_KILLED);
                }
                thread_kill(t, status, TWEAK_EXIT_KILLED, 0);
                return sched_switch(frame, 0);
            }
            if (target->proc->nthreads <= 1) {
                process_kill(target->proc, status, TWEAK_EXIT_KILLED, 0);
            } else {
                thread_kill(target, status, TWEAK_EXIT_KILLED, 0);
            }
            ret = 0;
        }
        break;
    }
    case TWEAK_SYS_THREAD_GET_CONTEXT:
        ret = sys_get_context(t, frame, (i64)a0, a1, a2);
        break;
    case TWEAK_SYS_THREAD_SET_CONTEXT:
        ret = sys_set_context(t, frame, (i64)a0, a1, a2, &restored);
        break;
    case TWEAK_SYS_APC_DISPATCHER:
        if (a0 >= TWEAK_USER_LIMIT) {
            ret = -TWEAK_ERR_INVAL;
        } else {
            ret = (i64)p->apc_dispatcher;
            p->apc_dispatcher = a0;
            if (a0 == 0) {
                process_flush_apcs(p);
            }
        }
        break;
    case TWEAK_SYS_APC_QUEUE: {
        Thread *target = 0;
        ret = thread_handle(p, (i64)a0, HANDLE_RIGHT_ALERT, &target);
        if (ret == 0) {
            u64 args[3] = {a2, a3, a4};
            ret = thread_queue_apc(target, a1, args);
        }
        break;
    }
    case TWEAK_SYS_APC_RETURN:
        ret = sys_apc_return(t, frame, a0);
        restored = ret == 0;
        break;
    case TWEAK_SYS_NS_CREATE:
        ret = sys_ns_create(p, a0, a1, a2, a3, a4, a5);
        break;
    case TWEAK_SYS_NS_PUBLISH:
        ret = sys_ns_publish(p, (i64)a0, a1, a2);
        break;
    case TWEAK_SYS_NS_OPEN:
        ret = sys_ns_open(p, a0, a1, a2, a3);
        break;
    case TWEAK_SYS_FILE_CREATE:
        ret = sys_file_create(p, a0, a1);
        break;
    case TWEAK_SYS_FILE_READ:
        ret = sys_file_rw(p, (i64)a0, a1, a2, a3, 0);
        break;
    case TWEAK_SYS_FILE_WRITE:
        ret = sys_file_rw(p, (i64)a0, a1, a2, a3, 1);
        break;
    case TWEAK_SYS_FILE_QUERY:
        ret = sys_file_query(p, (i64)a0, a1);
        break;
    case TWEAK_SYS_COMPLETION_CREATE:
        ret = sys_completion_create(p);
        break;
    case TWEAK_SYS_COMPLETION_POST:
        ret = sys_completion_post(p, (i64)a0, a1, (i64)a2, a3);
        break;
    case TWEAK_SYS_COMPLETION_GET:
        ret = sys_completion_get(t, frame, (i64)a0, a1, a2, &blocked);
        break;
    case TWEAK_SYS_IO_SUBMIT:
        ret = sys_io_submit(p, a0);
        break;
    case TWEAK_SYS_IO_CANCEL:
        ret = sys_io_cancel(p, (i64)a0, a1);
        break;
    case TWEAK_SYS_VOLUME_INFO:
        ret = sys_volume_info(p, a0, a1, a2);
        break;
    case TWEAK_SYS_FS_OPEN:
        ret = sys_fs_open(p, a0, a1, a2, a3);
        break;
    case TWEAK_SYS_FS_READDIR:
        ret = sys_fs_readdir(p, a0, a1, a2, a3, a4, a5);
        break;
    case TWEAK_SYS_IMAGE_CREATE:
        ret = sys_image_create(p, (i64)a0);
        break;
    case TWEAK_SYS_IMAGE_QUERY:
        ret = sys_image_query(p, (i64)a0, a1, a2);
        break;
    case TWEAK_SYS_IMAGE_MAP:
        ret = sys_image_map(p, (i64)a0, a1, a2);
        break;
    case TWEAK_SYS_IMAGE_UNMAP:
        ret = vm_unmap_image(&p->vm, a0);
        break;
    case TWEAK_SYS_PROCESS_CREATE_IMAGE:
        ret = sys_process_create_image(p, (i64)a0, a1, a2, (i64)a3, a4);
        break;
    case TWEAK_SYS_PROCESS_SPAWN:
        ret = sys_process_spawn(p, (i64)a0, a1, a2);
        break;
    case TWEAK_SYS_PIPE_CREATE:
        ret = sys_pipe_create(p, a0);
        break;
    case TWEAK_SYS_PIPE_READ:
        ret = sys_pipe_rw(p, (i64)a0, a1, a2, 0);
        break;
    case TWEAK_SYS_PIPE_WRITE:
        ret = sys_pipe_rw(p, (i64)a0, a1, a2, 1);
        break;
    case TWEAK_SYS_INPUT_OPEN:
        ret = sys_input_open(p, a0);
        break;
    case TWEAK_SYS_INPUT_READ:
        ret = sys_input_read(p, (i64)a0, a1, a2);
        break;
    case TWEAK_SYS_DISPLAY_INFO:
        ret = sys_display_info(p, a0, a1);
        break;
    case TWEAK_SYS_DISPLAY_MAP:
        ret = sys_display_map(p, a0);
        break;
    case TWEAK_SYS_FS_MKDIR:
        ret = sys_fs_mkdir(p, a0, a1, a2);
        break;
    case TWEAK_SYS_FS_REMOVE:
        ret = sys_fs_remove(p, a0, a1, a2);
        break;
    case TWEAK_SYS_FS_RENAME:
        ret = sys_fs_rename(p, a0, a1, a2, a3, a4);
        break;
    case TWEAK_SYS_FILE_SET_SIZE:
        ret = sys_file_set_size(p, (i64)a0, a1);
        break;
    case TWEAK_SYS_FS_STAT:
        ret = sys_fs_stat(p, a0, a1, a2, a3, a4);
        break;
    case TWEAK_SYS_FS_SNAPSHOT_CREATE:
        ret = sys_fs_snapshot_create(p, a0, a1, a2);
        break;
    case TWEAK_SYS_FS_SNAPSHOT_LIST:
        ret = sys_fs_snapshot_list(p, a0, a1, a2, a3);
        break;
    case TWEAK_SYS_FS_SNAPSHOT_DELETE:
        ret = sys_fs_snapshot_delete(a0, a1);
        break;
    case TWEAK_SYS_FS_SNAPSHOT_ROLLBACK:
        ret = sys_fs_snapshot_rollback(a0, a1, a2, a3);
        break;
    case TWEAK_SYS_FS_BOOT_CONFIRM:
        ret = sys_fs_boot_confirm(a0);
        break;
    case TWEAK_SYS_INPUT_INFO: {
        TweakInputInfo ii;
        tweak_memset(&ii, 0, sizeof(ii));
        ii.size = sizeof(ii);
        ii.version = 1;
        input_driver_counters(&ii);
        ii.keys = input_key_count();
        ret = a1 < sizeof(ii) ? -TWEAK_ERR_INVAL
              : copy_to_user(p->cr3, a0, &ii, sizeof(ii)) ? -TWEAK_ERR_FAULT : 0;
        break;
    }
    case TWEAK_SYS_KLOG_READ: {
        const char *sa, *sb;
        u64 na, nb;
        if (a1 == 0) {
            ret = -TWEAK_ERR_INVAL;
            break;
        }
        klog_segments(a1, &sa, &na, &sb, &nb);
        ret = (na && copy_to_user(p->cr3, a0, sa, na)) || (nb && copy_to_user(p->cr3, a0 + na, sb, nb))
                  ? -TWEAK_ERR_FAULT
                  : (i64)(na + nb);
        break;
    }
    case TWEAK_SYS_PCI_INFO: {
        TweakPciDevice info;
        if (a2 < sizeof(info)) {
            ret = -TWEAK_ERR_INVAL;
            break;
        }
        ret = pcidev_info(p, (u32)a0, &info);
        if (ret == 0 && copy_to_user(p->cr3, a1, &info, sizeof(info))) {
            ret = -TWEAK_ERR_FAULT;
        }
        break;
    }
    case TWEAK_SYS_PCI_CLAIM:
        ret = a0 > 0xFFFFFFFFull ? -TWEAK_ERR_NOENT : pcidev_claim(p, (u32)a0);
        break;
    case TWEAK_SYS_PCI_COMMAND: {
        u32 cmd = 0;
        ret = a0 > 0xFFFFFFFFull || a1 > 0xFFFFFFFFull ? -TWEAK_ERR_INVAL : pcidev_command(p, (u32)a0, (u32)a1, &cmd);
        if (ret == 0) {
            ret = cmd;
        }
        break;
    }
    case TWEAK_SYS_PCI_CONFIG_READ: {
        u32 v = 0;
        ret = a0 > 0xFFFFFFFFull || a1 > 0xFFFFFFFFull ? -TWEAK_ERR_INVAL : pcidev_config_read(p, (u32)a0, (u32)a1, &v);
        if (ret == 0) {
            ret = v;
        }
        break;
    }
    case TWEAK_SYS_PCI_MAP_BAR: {
        u64 at = 0;
        ret = a0 > 0xFFFFFFFFull || a1 > 5 ? -TWEAK_ERR_INVAL : pcidev_map_bar(p, (u32)a0, (u32)a1, a2, a3, &at);
        if (ret == 0) {
            ret = (i64)at;
        }
        break;
    }
    case TWEAK_SYS_DMA_ALLOC: {
        u64 at = 0;
        ret = a1 > 0xFFFFFFFFull ? -TWEAK_ERR_INVAL : pcidev_dma_alloc(p, a0, (u32)a1, &at);
        if (ret == 0) {
            ret = (i64)at;
        }
        break;
    }
    case TWEAK_SYS_DMA_PHYS: {
        const u64 pages = pcidev_dma_pages(p, a0);
        if (!pages) {
            ret = -TWEAK_ERR_NOENT;
            break;
        }
        const u64 n = a2 < pages ? a2 : pages;
        ret = (i64)pages;
        for (u64 i = 0; i < n; i++) {
            u64 ph = 0;
            pcidev_dma_phys(p, a0, i, &ph);
            if (copy_to_user(p->cr3, a1 + i * 8, &ph, 8)) {
                ret = -TWEAK_ERR_FAULT;
                break;
            }
        }
        break;
    }
    case TWEAK_SYS_CLOCK_WALL: {
        u64 ns = clock_now_ns();
        ret = ns ? (i64)ns : -TWEAK_ERR_STATE;
        break;
    }
    case TWEAK_SYS_CLOCK_ADJUST: {
        /* At most a day either way: time zones, not arbitrary setting. */
        const i64 delta = (i64)a0;
        if (delta < -86400 || delta > 86400) {
            ret = -TWEAK_ERR_INVAL;
        } else if (clock_adjust(delta)) {
            ret = -TWEAK_ERR_STATE;
        } else {
            ret = (i64)clock_now();
            klog("clock: moved %d s by pid=%u\n", (int)delta, (unsigned)p->pid);
        }
        break;
    }
    case TWEAK_SYS_KERNEL_UPDATE:
        /* 0.20.2: the next boot's kernel (the BIOS boot partition). */
        klog("kupdate: requested by pid=%u name=%s\n", (unsigned)p->pid, p->name);
        ret = kupdate_from_user(p->cr3, a0, a1);
        break;
    case TWEAK_SYS_REBOOT:
        klog("reboot: requested by pid=%u name=%s\n", (unsigned)p->pid, p->name);
        volume_sync_all(); /* 0.21: batched file writes reach the disk first */
        machine_reboot();
    default:
        ret = -TWEAK_ERR_NOSYS;
        break;
    }
    if (blocked) {
        return sched_switch(frame, 0);
    }
    accept_syscall_result(p, num, ret);
    if (!restored) {
        frame->rax = (u64)ret;
    }
    if (t->apc_deliver && thread_deliver_apc(t, frame) != 0) {
        process_kill(p, -1, TWEAK_EXIT_FAULT, TWEAK_APC_FAULT_DETAIL);
        accept_check();
        return sched_switch(frame, 0);
    }
    accept_check();
    return frame;
}

/* Per-system-call CPU time (TSC cycles of kernel work until the call
 * returns or switches away), reported with the CPU report (process.c). */
static u64 g_sys_tsc[TWEAK_SYS_COUNT], g_sys_n[TWEAK_SYS_COUNT];
static u64 g_sys_tsc_rep[TWEAK_SYS_COUNT], g_sys_n_rep[TWEAK_SYS_COUNT];

static inline u64 sys_tsc(void) {
    u32 lo, hi;
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return ((u64)hi << 32) | lo;
}

/* A call that held the processor for 50 ms or more held up everything else
 * (sound first): the log names it, at most once a second. */
#define SLOW_CALL_TICKS 5u
static void note_slow(u64 num, u64 cycles, u64 now, const char *who) {
    static u64 tsc0, tick0, told;
    const u64 tick = timer_ticks();
    if (!tsc0) {
        tsc0 = now;
        tick0 = tick;
    }
    if (tick - tick0 < 100) {
        return;
    }
    const u64 per_tick = (now - tsc0) / (tick - tick0);
    if (cycles > per_tick * SLOW_CALL_TICKS && tick - told >= 100) {
        told = tick;
        klog("sys: call #%u of %s held the processor %u ms\n", (unsigned)num, who, (unsigned)(cycles * 10 / per_tick));
    }
}

InterruptFrame *syscall_dispatch(InterruptFrame *frame) {
    u64 num = frame->rax;
    u64 start = sys_tsc();
    char who[sizeof(((Process *)0)->name)];
    const u64 idles = sched_idles();
    const Process *p = proc_current();
    if (p) {
        tweak_memcpy(who, p->name, sizeof(who)); /* it may be gone afterwards */
    }
    InterruptFrame *r = syscall_dispatch_inner(frame);
    if (num < TWEAK_SYS_COUNT) {
        const u64 now = sys_tsc();
        g_sys_tsc[num] += now - start;
        g_sys_n[num]++;
        if (p && sched_idles() == idles) { /* else it waited for something */
            note_slow(num, now - start, now, who);
        }
    }
    return r;
}

void syscall_prof_report(u64 total) {
    if (!total) {
        return;
    }
    klog("sys 10s:");
    u8 shown[TWEAK_SYS_COUNT] = {0};
    for (int k = 0; k < 6; k++) {
        int best = -1;
        u64 best_d = 0;
        for (int i = 0; i < (int)TWEAK_SYS_COUNT; i++) {
            u64 d = g_sys_tsc[i] - g_sys_tsc_rep[i];
            if (!shown[i] && d > best_d) {
                best = i;
                best_d = d;
            }
        }
        if (best < 0 || best_d * 100 / total < 1) {
            break;
        }
        shown[best] = 1;
        klog(" | #%u %u%% %u calls", (unsigned)best, (unsigned)(best_d * 100 / total),
             (unsigned)(g_sys_n[best] - g_sys_n_rep[best]));
    }
    klog("\n");
    for (int i = 0; i < (int)TWEAK_SYS_COUNT; i++) {
        g_sys_tsc_rep[i] = g_sys_tsc[i];
        g_sys_n_rep[i] = g_sys_n[i];
    }
}

#include "tweak/kobject.h"
#include "tweak/string.h"

/* See include/tweak/kobject.h for the model: one global, flat, case-sensitive
 * table of weak name->object links. UP, non-preemptible; SMP needs one lock
 * (LOCK_NAMESPACE) over the whole table, ordered after the dispatcher lock. */

typedef struct {
    KObject *obj;
    char name[NAME_MAX];
} NameEntry;

static NameEntry g_ns[NAMESPACE_CAP];

int namespace_name_ok(const char *name, u64 len) {
    if (!name || len == 0 || len >= NAME_MAX) {
        return 0;
    }
    for (u64 i = 0; i < len; i++) {
        unsigned char c = (unsigned char)name[i];
        if (c < 0x21 || c > 0x7E) {
            return 0;
        }
    }
    return 1;
}

static int find(const char *name) {
    for (int i = 0; i < NAMESPACE_CAP; i++) {
        if (g_ns[i].obj && tweak_strcmp(g_ns[i].name, name) == 0) {
            return i;
        }
    }
    return -1;
}

int namespace_insert(KObject *o, const char *name) {
    if (find(name) >= 0) {
        return -1; /* caller distinguishes collision from a full table */
    }
    for (int i = 0; i < NAMESPACE_CAP; i++) {
        if (g_ns[i].obj == 0) {
            g_ns[i].obj = o;
            tweak_strcpy(g_ns[i].name, name, sizeof(g_ns[i].name));
            o->name_slot = (u16)(i + 1);
            return i;
        }
    }
    return -1;
}

KObject *namespace_lookup(const char *name, u32 type) {
    int i = find(name);
    if (i < 0) {
        return 0;
    }
    KObject *o = g_ns[i].obj;
    if (o->type != type || kobj_ref(o) != 0) {
        return 0;
    }
    return o;
}

u32 namespace_type_at(const char *name) {
    int i = find(name);
    return i < 0 ? KOBJ_NONE : g_ns[i].obj->type;
}

void namespace_forget(KObject *o) {
    if (o && o->name_slot) {
        int i = (int)o->name_slot - 1;
        g_ns[i].obj = 0;
        g_ns[i].name[0] = 0;
        o->name_slot = 0;
    }
}

u32 namespace_live(void) {
    u32 n = 0;
    for (int i = 0; i < NAMESPACE_CAP; i++) {
        n += g_ns[i].obj != 0;
    }
    return n;
}

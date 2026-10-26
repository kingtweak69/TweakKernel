#include "tweak/input.h"

#include "tweak/string.h"
#include "tweak/timer.h"
#include "tweak/usercopy.h"

static struct {
    KObject obj;
    TweakKeyEvent q[INPUT_QUEUE];
    u32 head;
    u32 count;
    u8 mods;
    u32 dropped;
} g_in;

static int input_signaled(const KObject *o, const struct Thread *t) {
    (void)o;
    (void)t;
    return g_in.count > 0;
}

static void input_destroy(KObject *o) {
    (void)o; /* the kernel's own reference keeps the queue alive */
}

static const KObjectOps g_input_ops = {input_destroy, input_signaled, 0};

void input_init(void) {
    tweak_memset(&g_in, 0, sizeof(g_in));
    kobj_init(&g_in.obj, KOBJ_INPUT, &g_input_ops, KOBJ_REF_MAX);
}

KObject *input_object(void) {
    return &g_in.obj;
}

static u8 mod_bit(u16 usage) {
    switch (usage) {
    case 0xE0:
    case 0xE4:
        return TWEAK_MOD_CTRL;
    case 0xE1:
    case 0xE5:
        return TWEAK_MOD_SHIFT;
    case 0xE2:
    case 0xE6:
        return TWEAK_MOD_ALT;
    case 0xE3:
    case 0xE7:
        return TWEAK_MOD_GUI;
    default:
        return 0;
    }
}

void input_key(u16 usage, int pressed) {
    if (usage == 0 || g_in.obj.refs == 0) {
        return;
    }
    u8 bit = mod_bit(usage);
    if (bit) {
        g_in.mods = pressed ? (u8)(g_in.mods | bit) : (u8)(g_in.mods & ~bit);
    } else if (usage == 0x39 && pressed) {
        g_in.mods ^= TWEAK_MOD_CAPS;
    }
    if (g_in.count == INPUT_QUEUE) {
        g_in.dropped++; /* full: the newest event is lost, never the oldest */
        return;
    }
    TweakKeyEvent *e = &g_in.q[(g_in.head + g_in.count) % INPUT_QUEUE];
    e->usage = usage;
    e->pressed = (u8)(pressed != 0);
    e->mods = g_in.mods;
    e->time = (u32)timer_ticks();
    g_in.count++;
    kobj_signal(&g_in.obj);
}

i64 input_read(u64 cr3, u64 user, u64 max) {
    u64 n = 0;
    while (n < max && g_in.count) {
        if (copy_to_user(cr3, user + n * sizeof(TweakKeyEvent), &g_in.q[g_in.head], sizeof(TweakKeyEvent)) != 0) {
            return n ? (i64)n : -TWEAK_ERR_FAULT;
        }
        g_in.head = (g_in.head + 1) % INPUT_QUEUE;
        g_in.count--;
        n++;
    }
    return (i64)n;
}

u32 input_pending(void) {
    return g_in.count;
}

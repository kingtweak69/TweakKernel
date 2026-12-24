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

static struct {
    KObject obj;
    TweakPointerEvent q[INPUT_QUEUE];
    u32 head;
    u32 count;
    u32 dropped;
} g_ptr;

static int input_signaled(const KObject *o, const struct Thread *t) {
    (void)t;
    return o == &g_ptr.obj ? g_ptr.count > 0 : g_in.count > 0;
}

static void input_destroy(KObject *o) {
    (void)o; /* the kernel's own reference keeps the queues alive */
}

static const KObjectOps g_input_ops = {input_destroy, input_signaled, 0};

void input_init(void) {
    tweak_memset(&g_in, 0, sizeof(g_in));
    tweak_memset(&g_ptr, 0, sizeof(g_ptr));
    kobj_init(&g_in.obj, KOBJ_INPUT, &g_input_ops, KOBJ_REF_MAX);
    kobj_init(&g_ptr.obj, KOBJ_INPUT, &g_input_ops, KOBJ_REF_MAX);
}

KObject *input_object(u32 device) {
    return device == TWEAK_INPUT_KEYBOARD ? &g_in.obj : device == TWEAK_INPUT_POINTER ? &g_ptr.obj : 0;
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

static u32 g_keys;
static void (*g_led_hook)(u8 locks);

void input_set_led_hook(void (*fn)(u8 locks)) {
    g_led_hook = fn;
}

u8 input_locks(void) {
    return (u8)(g_in.mods & (TWEAK_MOD_CAPS | TWEAK_MOD_NUM));
}

u32 input_key_count(void) {
    return g_keys;
}

void input_key(u16 usage, int pressed) {
    g_keys++;
    if (usage == 0) {
        return;
    }
    u8 bit = mod_bit(usage);
    if (bit) {
        g_in.mods = pressed ? (u8)(g_in.mods | bit) : (u8)(g_in.mods & ~bit);
    } else if ((usage == 0x39 || usage == 0x53) && pressed) {
        /* Caps Lock and Num Lock toggle even with no reader, so the lights
         * and the state never disagree. */
        g_in.mods ^= usage == 0x39 ? TWEAK_MOD_CAPS : TWEAK_MOD_NUM;
        if (g_led_hook) {
            g_led_hook(input_locks());
        }
    }
    if (g_in.obj.refs == 0) {
        return;
    }
    if (g_in.count == INPUT_QUEUE) {
        g_in.dropped++; /* full: the newest event is lost, never the oldest */
        return;
    }
    TweakKeyEvent *e = &g_in.q[(g_in.head + g_in.count) % INPUT_QUEUE];
    e->usage = usage;
    e->pressed = (u8)(pressed != 0);
    e->mods = g_in.mods;
    e->time = (u32)(timer_now_ns() / 10000000ull);
    g_in.count++;
    kobj_signal(&g_in.obj);
}

static i32 clamp_add(i32 a, i32 b) {
    i64 s = (i64)a + b;
    return s > 0x7FFFFFFF ? 0x7FFFFFFF : s < -0x7FFFFFFF ? -0x7FFFFFFF : (i32)s;
}

void input_pointer(i32 dx, i32 dy, i32 wheel, u8 buttons) {
    if (g_ptr.obj.refs == 0) {
        return;
    }
    buttons &= TWEAK_BUTTON_LEFT | TWEAK_BUTTON_RIGHT | TWEAK_BUTTON_MIDDLE;
    if (g_ptr.count) {
        /* Motion with unchanged buttons joins the newest pending event, so
         * a slow reader sees the total movement instead of losing events. */
        TweakPointerEvent *last = &g_ptr.q[(g_ptr.head + g_ptr.count - 1) % INPUT_QUEUE];
        if (last->buttons == buttons && !(last->flags & TWEAK_POINTER_ABSOLUTE)) {
            last->dx = clamp_add(last->dx, dx);
            last->dy = clamp_add(last->dy, dy);
            last->wheel = (i16)(last->wheel + wheel > 32767 ? 32767 : last->wheel + wheel < -32767 ? -32767
                                                                                                 : last->wheel + wheel);
            last->time = (u32)(timer_now_ns() / 10000000ull);
            kobj_signal(&g_ptr.obj);
            return;
        }
    }
    if (g_ptr.count == INPUT_QUEUE) {
        g_ptr.dropped++;
        return;
    }
    TweakPointerEvent *e = &g_ptr.q[(g_ptr.head + g_ptr.count) % INPUT_QUEUE];
    tweak_memset(e, 0, sizeof(*e));
    e->dx = dx;
    e->dy = dy;
    e->wheel = (i16)(wheel > 32767 ? 32767 : wheel < -32767 ? -32767 : wheel);
    e->buttons = buttons;
    e->time = (u32)(timer_now_ns() / 10000000ull);
    g_ptr.count++;
    kobj_signal(&g_ptr.obj);
}

void input_pointer_abs(u32 x, u32 y, i32 wheel, u8 buttons) {
    if (g_ptr.obj.refs == 0) {
        return;
    }
    buttons &= TWEAK_BUTTON_LEFT | TWEAK_BUTTON_RIGHT | TWEAK_BUTTON_MIDDLE;
    x = x > TWEAK_POINTER_ABS_MAX ? TWEAK_POINTER_ABS_MAX : x;
    y = y > TWEAK_POINTER_ABS_MAX ? TWEAK_POINTER_ABS_MAX : y;
    if (g_ptr.count) {
        /* A newer position with the same buttons replaces a pending one. */
        TweakPointerEvent *last = &g_ptr.q[(g_ptr.head + g_ptr.count - 1) % INPUT_QUEUE];
        if (last->buttons == buttons && (last->flags & TWEAK_POINTER_ABSOLUTE)) {
            last->dx = (i32)x;
            last->dy = (i32)y;
            last->wheel = (i16)(last->wheel + wheel > 32767 ? 32767 : last->wheel + wheel < -32767 ? -32767
                                                                                                 : last->wheel + wheel);
            last->time = (u32)(timer_now_ns() / 10000000ull);
            kobj_signal(&g_ptr.obj);
            return;
        }
    }
    if (g_ptr.count == INPUT_QUEUE) {
        g_ptr.dropped++;
        return;
    }
    TweakPointerEvent *e = &g_ptr.q[(g_ptr.head + g_ptr.count) % INPUT_QUEUE];
    tweak_memset(e, 0, sizeof(*e));
    e->dx = (i32)x;
    e->dy = (i32)y;
    e->wheel = (i16)(wheel > 32767 ? 32767 : wheel < -32767 ? -32767 : wheel);
    e->buttons = buttons;
    e->flags = TWEAK_POINTER_ABSOLUTE;
    e->time = (u32)(timer_now_ns() / 10000000ull);
    g_ptr.count++;
    kobj_signal(&g_ptr.obj);
}

u64 input_event_size(const KObject *obj) {
    return obj == &g_ptr.obj ? sizeof(TweakPointerEvent) : sizeof(TweakKeyEvent);
}

i64 input_read(KObject *obj, u64 cr3, u64 user, u64 max) {
    int ptr = obj == &g_ptr.obj;
    u32 *head = ptr ? &g_ptr.head : &g_in.head;
    u32 *count = ptr ? &g_ptr.count : &g_in.count;
    u64 size = input_event_size(obj);
    u64 n = 0;
    while (n < max && *count) {
        const void *src = ptr ? (const void *)&g_ptr.q[*head] : (const void *)&g_in.q[*head];
        if (copy_to_user(cr3, user + n * size, src, size) != 0) {
            return n ? (i64)n : -TWEAK_ERR_FAULT;
        }
        *head = (*head + 1) % INPUT_QUEUE;
        (*count)--;
        n++;
    }
    return (i64)n;
}

u32 input_pending(void) {
    return g_in.count;
}

u32 input_pointer_pending(void) {
    return g_ptr.count;
}

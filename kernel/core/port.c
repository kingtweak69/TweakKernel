#include "tweak/port.h"
#include "tweak/panic.h"
#include "tweak/string.h"

typedef struct {
    KObject obj;
    u32 head;
    u32 count;
    u16 len[PORT_Q];
    u8 data[PORT_Q][PORT_MSG];
} Port;

static Port g_port[PORT_SLOTS];

static void port_destroy(KObject *o) {
    if (o->wait_head) {
        panic("port destroyed with waiters");
    }
    tweak_memset(o, 0, sizeof(Port));
}

static int port_signaled(const KObject *o, const struct Thread *t) {
    (void)t;
    return ((const Port *)o)->count != 0;
}

/* Generic waits observe a port without consuming; RECV dequeues itself. */
static const KObjectOps g_port_ops = {port_destroy, port_signaled, 0};

int port_create(void) {
    for (int i = 0; i < PORT_SLOTS; i++) {
        if (g_port[i].obj.refs != 0) {
            continue;
        }
        tweak_memset(&g_port[i], 0, sizeof(g_port[i]));
        kobj_init(&g_port[i].obj, KOBJ_PORT, &g_port_ops, PORT_REF_MAX);
        return i;
    }
    return -1;
}

static Port *live(int id) {
    if (id < 0 || id >= PORT_SLOTS || g_port[id].obj.refs == 0) {
        return 0;
    }
    return &g_port[id];
}

int port_ref(int id) {
    Port *port = live(id);
    return port ? kobj_ref(&port->obj) : -1;
}

void port_unref(int id) {
    Port *port = live(id);
    if (port) {
        kobj_unref(&port->obj);
    }
}

KObject *port_object(int id) {
    Port *port = live(id);
    return port ? &port->obj : 0;
}

int port_id_of(const KObject *obj) {
    for (int i = 0; i < PORT_SLOTS; i++) {
        if (obj == &g_port[i].obj && g_port[i].obj.refs) {
            return i;
        }
    }
    return -1;
}

u32 port_live_count(void) {
    u32 n = 0;
    for (int i = 0; i < PORT_SLOTS; i++) {
        n += g_port[i].obj.refs != 0;
    }
    return n;
}

int port_send(int id, const void *src, u32 len) {
    Port *port = live(id);
    if (port == 0 || src == 0 || len == 0 || len > PORT_MSG) {
        return -2;
    }
    if (port->count >= PORT_Q) {
        return -1;
    }
    u32 slot = (port->head + port->count) % PORT_Q;
    tweak_memcpy(port->data[slot], src, len);
    port->len[slot] = (u16)len;
    port->count++;
    return 0;
}

int port_recv(int id, void *dst, u32 cap, u32 *out_len) {
    Port *port = live(id);
    if (port == 0 || dst == 0 || out_len == 0 || cap == 0) {
        return -2;
    }
    if (port->count == 0) {
        return -1;
    }
    u32 n = port->len[port->head];
    if (n > cap) {
        n = cap;
    }
    tweak_memcpy(dst, port->data[port->head], n);
    port->head = (port->head + 1) % PORT_Q;
    port->count--;
    *out_len = n;
    return 0;
}

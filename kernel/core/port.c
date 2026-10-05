#include "tweak/port.h"
#include "tweak/string.h"

#define PORT_SLOTS 8

typedef struct {
    u32 refs;
    u32 head;
    u32 count;
    u16 len[PORT_Q];
    u8 data[PORT_Q][PORT_MSG];
} Port;

static Port g_port[PORT_SLOTS];

int port_create(void) {
    for (int i = 0; i < PORT_SLOTS; i++) {
        if (g_port[i].refs != 0) {
            continue;
        }
        tweak_memset(&g_port[i], 0, sizeof(g_port[i]));
        g_port[i].refs = 1;
        return i;
    }
    return -1;
}

static Port *live(int id) {
    if (id < 0 || id >= PORT_SLOTS || g_port[id].refs == 0) {
        return 0;
    }
    return &g_port[id];
}

int port_ref(int id) {
    Port *port = live(id);
    if (!port || port->refs >= PORT_REF_MAX) return -1;
    port->refs++;
    return 0;
}

void port_unref(int id) {
    Port *port = live(id);
    if (port == 0) {
        return;
    }
    port->refs--;
    if (port->refs == 0) {
        tweak_memset(port, 0, sizeof(*port));
    }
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

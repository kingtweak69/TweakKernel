#include "tweak/hid.h"

#include "tweak/input.h"
#include "tweak/string.h"

/* Descriptor types and fields (USB 2.0 ch. 9, HID 1.11). */
#define DT_CONFIG 2
#define DT_INTERFACE 4
#define DT_ENDPOINT 5

int hid_parse_config(const u8 *d, u32 len, HidIface *out, int max) {
    if (len < 9 || d[1] != DT_CONFIG || d[0] < 9) {
        return -1;
    }
    u32 total = (u32)d[2] | ((u32)d[3] << 8);
    if (total < len) {
        len = total; /* ignore anything past the declared length */
    }
    u8 config = d[5];
    int n = 0;
    int cur = -1; /* index in out[] of the interface being read, or -1 */
    for (u32 off = 0; off < len;) {
        if (off + 2 > len) {
            return -1;
        }
        u8 dl = d[off];
        if (dl < 2 || off + dl > len) {
            return -1;
        }
        const u8 *p = d + off;
        if (p[1] == DT_INTERFACE) {
            if (dl < 9) {
                return -1;
            }
            cur = -1;
            /* class HID, subclass boot, protocol keyboard or mouse, or a hub;
             * only the default alternate setting */
            int boot = p[5] == 3 && p[6] == 1 && (p[7] == HID_PROTO_KEYBOARD || p[7] == HID_PROTO_MOUSE);
            int hub = p[5] == 9;
            if (p[3] == 0 && (boot || hub) && n < max) {
                tweak_memset(&out[n], 0, sizeof(out[n]));
                out[n].config = config;
                out[n].iface = p[2];
                out[n].protocol = hub ? (u8)HID_PROTO_HUB : p[7];
                cur = n;
            }
        } else if (p[1] == DT_ENDPOINT && cur >= 0) {
            if (dl < 7) {
                return -1;
            }
            u16 mps = (u16)(((u32)p[4] | ((u32)p[5] << 8)) & 0x7FF);
            /* the first interrupt IN endpoint of the interface */
            if ((p[2] & 0x80) && (p[3] & 3) == 3 && out[cur].ep == 0 && mps > 0 && (p[2] & 0x0F) != 0) {
                out[cur].ep = p[2];
                out[cur].max_packet = mps;
                out[cur].interval = p[6];
                n++;
                cur = -1;
            }
        }
        off += dl;
    }
    return n;
}

u8 hid_xhci_interval(u32 speed, u8 binterval) {
    if (speed >= 3) {
        /* high/super speed: bInterval is the exponent + 1 (1..16) */
        u8 e = binterval ? (u8)(binterval - 1) : 0;
        return e > 15 ? 15 : e;
    }
    /* full/low speed: bInterval frames of 1 ms = 8 microframes each; the
     * largest power of two not above it */
    u32 uf = (binterval ? binterval : 1) * 8u;
    u8 e = 0;
    while (e < 15 && (2u << e) <= uf) {
        e++;
    }
    return e < 3 ? 3 : e;
}

int usb_parse_hub(const u8 *d, u32 len, UsbHub *out) {
    if (len < 7 || d[0] < 7 || d[1] != 0x29 || d[2] == 0 || d[2] > 15) {
        return -1;
    }
    out->ports = d[2];
    out->think_time = (u8)((d[3] >> 5) & 3);
    out->power_good = d[5];
    return 0;
}

u32 usb_hub_port_speed(u16 port_status) {
    return (port_status & (1u << 9)) ? 2u : (port_status & (1u << 10)) ? 3u : 1u;
}

u32 usb_child_route(u32 route, u32 depth, u32 port) {
    if (depth >= 5 || port == 0 || port > 15) {
        return ~0u;
    }
    return route | (port << (4 * depth));
}

static int has(const u8 *keys, u8 usage) {
    for (int i = 0; i < 6; i++) {
        if (keys[i] == usage) {
            return 1;
        }
    }
    return 0;
}

void hid_keyboard_report(HidKeyboard *k, const u8 *r, u32 len) {
    if (len < 8) {
        return;
    }
    for (int i = 2; i < 8; i++) {
        if (r[i] >= 1 && r[i] <= 3) {
            return; /* rollover/error: the state is unknown, keep the last one */
        }
    }
    u8 changed = (u8)(k->last[0] ^ r[0]);
    for (int b = 0; b < 8; b++) {
        if (changed & (1u << b)) {
            input_key((u16)(0xE0 + b), (r[0] >> b) & 1);
        }
    }
    for (int i = 2; i < 8; i++) {
        if (k->last[i] && !has(r + 2, k->last[i])) {
            input_key(k->last[i], 0);
        }
    }
    for (int i = 2; i < 8; i++) {
        if (r[i] && !has(k->last + 2, r[i])) {
            input_key(r[i], 1);
        }
    }
    tweak_memcpy(k->last, r, 8);
}

void hid_keyboard_release(HidKeyboard *k) {
    u8 none[8] = {0};
    hid_keyboard_report(k, none, 8);
}

void hid_mouse_report(const u8 *r, u32 len) {
    if (len < 3) {
        return;
    }
    i32 wheel = len >= 4 ? (i32)(i8)r[3] : 0;
    input_pointer((i32)(i8)r[1], (i32)(i8)r[2], wheel, (u8)(r[0] & 7));
}

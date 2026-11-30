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
        } else if (p[1] == 0x21 && cur >= 0 && dl >= 9 && p[6] == 0x22) {
            out[cur].report_len = (u16)(p[7] | (p[8] << 8)); /* HID descriptor: the report descriptor */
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

/* ------------------------------------------------ report-protocol mice */

#define HID_MAX_USAGES 16

typedef struct {
    u32 page, size, count, id;
    i32 lmin, lmax; /* logical minimum and maximum (0.20.2: tablets) */
} HidGlobals;

/* Sign-extends the `size`-bit field at `bit` of r (size 1..32). */
static i32 field(const u8 *r, u32 bit, u32 size, int is_signed) {
    u32 v = 0;
    for (u32 i = 0; i < size; i++) {
        const u32 b = bit + i;
        v |= (u32)((r[b >> 3] >> (b & 7)) & 1) << i;
    }
    if (is_signed && size < 32 && (v >> (size - 1)) & 1) {
        v |= ~0u << size;
    }
    return (i32)v;
}

u32 hid_abs_scale(i32 v, i32 min, i32 max) {
    if (max <= min || v <= min) {
        return 0;
    }
    if (v >= max) {
        return TWEAK_POINTER_ABS_MAX;
    }
    return (u32)(((u64)(u32)(v - min) * TWEAK_POINTER_ABS_MAX + (u64)(u32)(max - min) / 2) / (u64)(u32)(max - min));
}

int hid_parse_mouse_layout(const u8 *d, u32 len, HidMouseLayout *out) {
    tweak_memset(out, 0, sizeof(*out));
    HidGlobals g = {0, 0, 0, 0, 0, 0};
    HidGlobals stack[4];
    u32 depth = 0;
    u32 usages[HID_MAX_USAGES];
    u32 nusage = 0, umin = 0, umax = 0, have_range = 0;
    u32 bits[256]; /* input bits so far, per report ID */
    tweak_memset(bits, 0, sizeof(bits));
    int found = 0;
    HidMouseLayout cand;
    tweak_memset(&cand, 0, sizeof(cand));
    u32 cand_id = 0;
    int have_buttons = 0, have_x = 0, have_y = 0, have_wheel = 0;
    int any_id = 0;

    for (u32 off = 0; off < len;) {
        const u8 b = d[off];
        if (b == 0xFE) { /* long item: skip */
            if (off + 3 > len) {
                return -1;
            }
            off += 3u + d[off + 1];
            continue;
        }
        u32 size = b & 3;
        if (size == 3) {
            size = 4;
        }
        if (off + 1 + size > len) {
            return -1;
        }
        u32 v = 0;
        for (u32 i = 0; i < size; i++) {
            v |= (u32)d[off + 1 + i] << (8 * i);
        }
        const u32 type = (b >> 2) & 3, tag = b >> 4;
        off += 1 + size;
        if (type == 1) { /* global */
            /* Logical limits are signed in the item's size. */
            const i32 sv = size == 1 ? (i32)(i8)v : size == 2 ? (i32)(i16)v : (i32)v;
            switch (tag) {
            case 0: g.page = v; break;
            case 1: g.lmin = sv; break;
            case 2: g.lmax = sv; break;
            case 7: g.size = v; break;
            case 8:
                if (v == 0 || v > 255) {
                    return -1;
                }
                g.id = v;
                any_id = 1;
                break;
            case 9: g.count = v; break;
            case 10:
                if (depth < 4) {
                    stack[depth++] = g;
                }
                break;
            case 11:
                if (depth) {
                    g = stack[--depth];
                }
                break;
            default: break;
            }
            continue;
        }
        if (type == 2) { /* local */
            const u32 usage = size == 4 ? v : (g.page << 16) | v;
            if (tag == 0 && nusage < HID_MAX_USAGES) {
                usages[nusage++] = usage;
            } else if (tag == 1) {
                umin = usage;
                have_range = 1;
            } else if (tag == 2) {
                umax = usage;
                have_range = 1;
            }
            continue;
        }
        if (type == 0) { /* main */
            if (tag == 8) { /* Input */
                if (g.size == 0 || g.size > 32 || g.count > 64) {
                    return -1;
                }
                const u32 id = g.id;
                for (u32 i = 0; i < g.count; i++) {
                    const u32 at = bits[id];
                    if (!(v & 1)) { /* data, not constant padding */
                        u32 u;
                        if (nusage) {
                            u = usages[i < nusage ? i : nusage - 1];
                        } else if (have_range) {
                            u = umin + i <= umax ? umin + i : umax;
                        } else {
                            u = 0;
                        }
                        const u32 page = u >> 16, id16 = u & 0xFFFF;
                        if (!have_x || id == cand_id) {
                            if (page == 9 && (v & 2)) { /* a button (variable) */
                                if (cand.buttons == 0) {
                                    cand.buttons_bit = (u16)at;
                                }
                                if (cand.buttons < 8 && at == cand.buttons_bit + cand.buttons) {
                                    cand.buttons++;
                                }
                                have_buttons = 1;
                                cand_id = id;
                            } else if (page == 1 && id16 == 0x30 && !have_x) {
                                cand.x_bit = (u16)at;
                                cand.x_size = (u8)g.size;
                                /* Input flag bit 2 clear: absolute (a tablet). */
                                cand.absolute = (v & 4) ? 0 : 1;
                                cand.x_min = g.lmin;
                                cand.x_max = g.lmax;
                                have_x = 1;
                                cand_id = id;
                            } else if (page == 1 && id16 == 0x31 && !have_y) {
                                cand.y_bit = (u16)at;
                                cand.y_size = (u8)g.size;
                                cand.y_min = g.lmin;
                                cand.y_max = g.lmax;
                                have_y = 1;
                            } else if (page == 1 && id16 == 0x38 && !have_wheel) {
                                cand.wheel_bit = (u16)at;
                                cand.wheel_size = (u8)g.size;
                                have_wheel = 1;
                            }
                        }
                    }
                    if (at + g.size > 2048) {
                        return -1;
                    }
                    bits[id] = at + g.size;
                }
            }
            /* Main items end the local state. */
            nusage = 0;
            have_range = 0;
            umin = umax = 0;
            if (have_x && have_y && !found) {
                found = 1;
            }
            continue;
        }
    }
    if (!found || !have_x || !have_y) {
        return -1;
    }
    /* Buttons from a different report than X and Y are not used. */
    if (!have_buttons) {
        cand.buttons = 0;
    }
    cand.report_id = (u8)(any_id ? cand_id : 0);
    cand.bytes = (u16)((bits[cand_id] + 7) / 8);
    if (cand.x_size == 0 || cand.y_size == 0) {
        return -1;
    }
    /* An absolute axis needs a range to scale from. */
    if (cand.absolute && (cand.x_max <= cand.x_min || cand.y_max <= cand.y_min)) {
        return -1;
    }
    *out = cand;
    return 0;
}

void hid_mouse_report_layout(const HidMouseLayout *l, const u8 *r, u32 len) {
    if (l->report_id) {
        if (len < 1 || r[0] != l->report_id) {
            return;
        }
        r++;
        len--;
    }
    if (len * 8 < (u32)l->x_bit + l->x_size || len * 8 < (u32)l->y_bit + l->y_size) {
        return;
    }
    if (l->absolute) {
        u8 buttons = 0;
        if (l->buttons && len * 8 >= (u32)l->buttons_bit + l->buttons) {
            buttons = (u8)field(r, l->buttons_bit, l->buttons, 0);
        }
        i32 wheel = 0;
        if (l->wheel_size && len * 8 >= (u32)l->wheel_bit + l->wheel_size) {
            wheel = field(r, l->wheel_bit, l->wheel_size, 1);
        }
        input_pointer_abs(hid_abs_scale(field(r, l->x_bit, l->x_size, l->x_min < 0), l->x_min, l->x_max),
                          hid_abs_scale(field(r, l->y_bit, l->y_size, l->y_min < 0), l->y_min, l->y_max), wheel,
                          (u8)(buttons & 7));
        return;
    }
    const i32 dx = field(r, l->x_bit, l->x_size, 1), dy = field(r, l->y_bit, l->y_size, 1);
    i32 wheel = 0;
    if (l->wheel_size && len * 8 >= (u32)l->wheel_bit + l->wheel_size) {
        wheel = field(r, l->wheel_bit, l->wheel_size, 1);
    }
    u8 buttons = 0;
    if (l->buttons && len * 8 >= (u32)l->buttons_bit + l->buttons) {
        buttons = (u8)field(r, l->buttons_bit, l->buttons, 0);
    }
    input_pointer(dx, dy, wheel, (u8)(buttons & 7));
}

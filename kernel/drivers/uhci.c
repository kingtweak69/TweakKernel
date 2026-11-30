#include "kernel/drivers/uhci.h"

#include "kernel/platform/pc/pci.h"
#include "tweak/arch.h"
#include "tweak/console.h"
#include "tweak/hid.h"
#include "tweak/pmm.h"
#include "tweak/string.h"
#include "tweak/timer.h"

/* UHCI design guide 1.1. Registers are 16-bit I/O ports at BAR4. */
#define USBCMD 0x00
#define USBSTS 0x02
#define USBINTR 0x04
#define FRNUM 0x06
#define FRBASEADD 0x08
#define SOFMOD 0x0C
#define PORTSC 0x10

#define CMD_RS 0x0001u
#define CMD_HCRESET 0x0002u
#define CMD_GRESET 0x0004u
#define CMD_CF 0x0040u
#define CMD_MAXP 0x0080u
#define STS_HALTED 0x0020u

#define PORT_CONNECT 0x0001u
#define PORT_CSC 0x0002u /* write 1 to clear */
#define PORT_ENABLE 0x0004u
#define PORT_PEDC 0x0008u /* write 1 to clear */
#define PORT_LOWSPEED 0x0100u
#define PORT_RESET 0x0200u

/* Link pointers. */
#define LP_T 1u  /* terminate */
#define LP_QH 2u /* points at a queue head */
#define LP_VF 4u /* depth first */

/* TD control and status. */
#define TD_ACTIVE (1u << 23)
#define TD_STALLED (1u << 22)
#define TD_ERRORS (0x76u << 16) /* stalled, buffer, babble, CRC/timeout, bitstuff (not NAK) */
#define TD_IOC (1u << 24)
#define TD_LS (1u << 26)
#define TD_CERR3 (3u << 27)

#define PID_SETUP 0x2Du
#define PID_IN 0x69u
#define PID_OUT 0xE1u

#define MAX_CTL 4
#define PORTS 2 /* every UHCI root hub has two */

typedef struct {
    u32 link, ctrl, token, buf;
    u32 pad[4]; /* 32 bytes: TDs are 16-byte aligned */
} Td;
typedef struct {
    u32 head, elem;
    u32 pad[2];
} Qh;

/* The second page of a controller. */
#define M_QH_INT 0x000  /* PORTS queue heads, one per device's interrupt endpoint */
#define M_QH_CTRL 0x040 /* control transfers */
#define M_TD_CTRL 0x100 /* up to 72 TDs */
#define CTRL_TDS 72
#define M_SETUP 0xA00
#define M_DATA 0xA40 /* control data, up to 1 KiB */
#define DATA_MAX 1024u
#define M_TD_INT 0xE40 /* one TD per device */
#define M_BUF_INT 0xF00 /* 64 bytes per device */

enum { DEV_NONE, DEV_POINTER, DEV_KEYBOARD };

typedef struct {
    u8 kind, addr, ls, ep, toggle, stopped;
    u16 mps;
    HidMouseLayout layout;
    HidKeyboard kbd;
} Dev;

typedef struct {
    u16 io;
    u64 frame_phys, mem_phys;
    u32 *frame;
    u8 *mem;
    Dev dev[PORTS];
} Ctl;

static Ctl g_ctl[MAX_CTL];
static u32 g_nctl;
static int g_ready;
static u32 g_keyboards, g_mice, g_tablets;

static u16 rd(const Ctl *c, u16 r) { return arch_inw((u16)(c->io + r)); }
static void wr(const Ctl *c, u16 r, u16 v) { arch_outw((u16)(c->io + r), v); }
static void delay(u64 ticks) { timer_wait_ticks(ticks, 50000000ULL * ticks); }
static void barrier(void) { __asm__ volatile("" ::: "memory"); }

static u32 phys_of(const Ctl *c, u32 off) { return (u32)(c->mem_phys + off); }
static volatile Td *td_at(Ctl *c, u32 off) { return (volatile Td *)(void *)(c->mem + off); }
static volatile Qh *qh_at(Ctl *c, u32 off) { return (volatile Qh *)(void *)(c->mem + off); }

static u32 token(u32 pid, u8 addr, u8 ep, u32 toggle, u32 len) {
    const u32 maxlen = len ? (len - 1) & 0x7FFu : 0x7FFu;
    return pid | ((u32)addr << 8) | ((u32)(ep & 0xF) << 15) | (toggle << 19) | (maxlen << 21);
}

/* A control transfer on endpoint 0: SETUP, data stage (IN or OUT, `len`
 * bytes through M_DATA), status stage. Returns the data bytes moved, or -1. */
static int control(Ctl *c, u8 addr, u8 ls, u16 mps, const u8 setup[8], u32 len) {
    const int in = (setup[0] & 0x80) != 0;
    if (len > DATA_MAX || mps == 0) {
        return -1;
    }
    tweak_memcpy(c->mem + M_SETUP, setup, 8);
    const u32 base = TD_CERR3 | TD_ACTIVE | (ls ? TD_LS : 0);
    u32 n = 0;
    volatile Td *t = td_at(c, M_TD_CTRL);
    t[n].ctrl = base;
    t[n].token = token(PID_SETUP, addr, 0, 0, 8);
    t[n].buf = phys_of(c, M_SETUP);
    n++;
    u32 toggle = 1;
    for (u32 done = 0; done < len; done += mps) {
        if (n >= CTRL_TDS - 1) {
            return -1;
        }
        const u32 chunk = len - done < mps ? len - done : mps;
        t[n].ctrl = base;
        t[n].token = token(in ? PID_IN : PID_OUT, addr, 0, toggle, chunk);
        t[n].buf = phys_of(c, M_DATA + done);
        toggle ^= 1;
        n++;
    }
    const u32 status = n;
    t[n].ctrl = base | TD_IOC;
    t[n].token = token(in && len ? PID_OUT : PID_IN, addr, 0, 1, 0);
    t[n].buf = 0;
    n++;
    for (u32 i = 0; i < n; i++) {
        t[i].link = i + 1 < n ? (phys_of(c, M_TD_CTRL + (i + 1) * (u32)sizeof(Td)) | LP_VF) : LP_T;
    }
    barrier();
    qh_at(c, M_QH_CTRL)->elem = phys_of(c, M_TD_CTRL);
    const u64 deadline = timer_ticks() + 50; /* 500 ms */
    int rc = -1;
    for (;;) {
        barrier();
        int failed = 0;
        for (u32 i = 0; i < n; i++) {
            const u32 st = t[i].ctrl;
            if (!(st & TD_ACTIVE) && (st & TD_ERRORS)) {
                failed = 1;
            }
        }
        if (failed) {
            break;
        }
        if (!(t[status].ctrl & TD_ACTIVE)) {
            u32 moved = 0;
            for (u32 i = 1; i < status; i++) {
                moved += (t[i].ctrl + 1) & 0x7FFu;
            }
            rc = (int)(moved > len ? len : moved);
            break;
        }
        if (timer_ticks() >= deadline) {
            break;
        }
        arch_pause();
    }
    qh_at(c, M_QH_CTRL)->elem = LP_T;
    barrier();
    delay(1); /* the controller may still hold the old element this frame */
    return rc;
}

static int request(Ctl *c, u8 addr, u8 ls, u16 mps, u8 type, u8 req, u16 value, u16 index, u32 len) {
    const u8 s[8] = {type, req, (u8)value, (u8)(value >> 8), (u8)index, (u8)(index >> 8), (u8)len,
                     (u8)(len >> 8)};
    return control(c, addr, ls, mps, s, len);
}

static void arm(Ctl *c, u32 port) {
    Dev *d = &c->dev[port];
    volatile Td *t = td_at(c, M_TD_INT + port * (u32)sizeof(Td));
    const u32 len = d->mps > 64 ? 64 : d->mps;
    t->link = LP_T;
    t->buf = phys_of(c, M_BUF_INT + port * 64u);
    t->token = token(PID_IN, d->addr, d->ep, d->toggle, len);
    barrier();
    t->ctrl = TD_CERR3 | TD_ACTIVE | (d->ls ? TD_LS : 0);
    barrier();
    qh_at(c, M_QH_INT + port * (u32)sizeof(Qh))->elem = phys_of(c, M_TD_INT + port * (u32)sizeof(Td));
}

/* The HID interface to use in a configuration descriptor. */
typedef struct {
    u8 config, iface, subclass, protocol, ep;
    u16 mps, report_len;
} Pick;

static int pick(const u8 *d, u32 len, Pick *out) {
    tweak_memset(out, 0, sizeof(*out));
    if (len < 9 || d[1] != 2) {
        return -1;
    }
    out->config = d[5];
    int in_hid = 0, found = 0;
    for (u32 off = 0; off + 2 <= len;) {
        const u32 l = d[off], type = d[off + 1];
        if (l < 2 || off + l > len) {
            return -1;
        }
        if (type == 4 && l >= 9) { /* interface */
            if (found) {
                break;
            }
            in_hid = d[off + 5] == 3; /* class HID */
            if (in_hid) {
                out->iface = d[off + 2];
                out->subclass = d[off + 6];
                out->protocol = d[off + 7];
                out->report_len = 0;
            }
        } else if (type == 0x21 && in_hid && l >= 9 && d[off + 6] == 0x22) { /* HID: report descriptor */
            out->report_len = (u16)(d[off + 7] | (d[off + 8] << 8));
        } else if (type == 5 && in_hid && l >= 7 && (d[off + 2] & 0x80) && (d[off + 3] & 3) == 3) {
            out->ep = d[off + 2] & 0x0F;
            out->mps = (u16)((d[off + 4] | (d[off + 5] << 8)) & 0x7FF);
            found = 1;
        }
        off += l;
    }
    return found ? 0 : -1;
}

static void set_up_port(Ctl *c, u32 port, u8 addr) {
    const u16 reg = (u16)(PORTSC + 2 * port);
    if (!(rd(c, reg) & PORT_CONNECT)) {
        return;
    }
    wr(c, reg, PORT_RESET);
    delay(6);
    wr(c, reg, 0);
    delay(1);
    for (int i = 0; i < 10 && !(rd(c, reg) & PORT_ENABLE); i++) {
        wr(c, reg, PORT_ENABLE | PORT_CSC | PORT_PEDC);
        delay(1);
    }
    const u16 sc = rd(c, reg);
    if (!(sc & PORT_ENABLE)) {
        klog("uhci: %x port %u did not enable (portsc=%x)\n", c->io, port + 1, sc);
        return;
    }
    const u8 ls = (sc & PORT_LOWSPEED) ? 1 : 0;
    delay(2);
    u8 *buf = c->mem + M_DATA;
    u16 mps = 8;
    if (request(c, 0, ls, mps, 0x80, 6, 0x0100, 0, 8) != 8) {
        klog("uhci: %x port %u: no device descriptor\n", c->io, port + 1);
        return;
    }
    mps = buf[7] ? buf[7] : 8;
    if (request(c, 0, ls, mps, 0x00, 5, addr, 0, 0) < 0) {
        klog("uhci: %x port %u: set address failed\n", c->io, port + 1);
        return;
    }
    delay(1);
    if (request(c, addr, ls, mps, 0x80, 6, 0x0100, 0, 18) != 18) {
        return;
    }
    const u16 vid = (u16)(buf[8] | (buf[9] << 8)), pid = (u16)(buf[10] | (buf[11] << 8));
    if (request(c, addr, ls, mps, 0x80, 6, 0x0200, 0, 9) != 9) {
        return;
    }
    u32 total = (u32)(buf[2] | (buf[3] << 8));
    if (total < 9 || total > DATA_MAX) {
        return;
    }
    if (request(c, addr, ls, mps, 0x80, 6, 0x0200, 0, total) != (int)total) {
        return;
    }
    Pick p;
    if (pick(buf, total, &p) != 0) {
        klog("uhci: port %u %s-speed %04x:%04x, not a HID device\n", port + 1, ls ? "low" : "full", vid, pid);
        return;
    }
    if (request(c, addr, ls, mps, 0x00, 9, p.config, 0, 0) < 0) {
        return;
    }
    request(c, addr, ls, mps, 0x21, 0x0A, 0, p.iface, 0); /* SET_IDLE 0: report only changes (optional) */
    Dev *d = &c->dev[port];
    tweak_memset(d, 0, sizeof(*d));
    d->addr = addr;
    d->ls = ls;
    d->ep = p.ep;
    d->mps = p.mps ? p.mps : 8;
    const char *what = 0;
    if (p.subclass == 1 && p.protocol == 1) { /* boot keyboard: boot reports */
        request(c, addr, ls, mps, 0x21, 0x0B, 0, p.iface, 0); /* SET_PROTOCOL boot */
        d->kind = DEV_KEYBOARD;
        g_keyboards++;
        what = "keyboard";
    } else if (p.report_len && p.report_len <= DATA_MAX &&
               request(c, addr, ls, mps, 0x81, 6, 0x2200, p.iface, p.report_len) == (int)p.report_len &&
               hid_parse_mouse_layout(buf, p.report_len, &d->layout) == 0) {
        d->kind = DEV_POINTER;
        if (d->layout.absolute) {
            g_tablets++;
            what = "tablet";
        } else {
            g_mice++;
            what = "mouse";
        }
    } else {
        klog("uhci: port %u %s-speed %04x:%04x HID, no keyboard or pointer in it\n", port + 1, ls ? "low" : "full",
             vid, pid);
        return;
    }
    klog("uhci: port %u %s-speed %04x:%04x %s ep %x mps %u\n", port + 1, ls ? "low" : "full", vid, pid, what,
         d->ep, d->mps);
    if (d->kind == DEV_POINTER && d->layout.absolute) {
        klog("uhci: tablet x %d..%d y %d..%d, %u buttons, wheel %s\n", d->layout.x_min, d->layout.x_max,
             d->layout.y_min, d->layout.y_max, d->layout.buttons, d->layout.wheel_size ? "yes" : "no");
    }
    arm(c, port);
}

static int setup(Ctl *c, const PciFunc *f) {
    const u32 bar = pci_read32(f->bus, f->dev, f->fn, 0x20);
    if (!(bar & 1) || (bar & ~3u) == 0 || (bar & ~3u) > 0xFFFF) {
        klog("uhci: %u:%u.%u no I/O BAR4\n", f->bus, f->dev, f->fn);
        return -1;
    }
    c->io = (u16)(bar & ~3u);
    /* I/O decoding and bus mastering on, INTx off (polled). */
    const u32 cmd = pci_read32(f->bus, f->dev, f->fn, 0x04);
    pci_write32(f->bus, f->dev, f->fn, 0x04, (cmd & 0xFFFFu) | 0x1u | 0x4u | 0x400u);
    /* Legacy support: no SMI keyboard emulation, clear its status. */
    const u32 leg = pci_read32(f->bus, f->dev, f->fn, 0xC0);
    pci_write32(f->bus, f->dev, f->fn, 0xC0, (leg & 0xFFFF0000u) | 0x8F00u);
    c->frame_phys = pmm_alloc();
    c->mem_phys = pmm_alloc();
    if (!c->frame_phys || !c->mem_phys || c->frame_phys >> 32 || c->mem_phys >> 32) {
        klog("uhci: no memory below 4 GiB\n");
        return -1;
    }
    c->frame = arch_page_pointer(c->frame_phys, 1);
    c->mem = arch_page_pointer(c->mem_phys, 1);
    tweak_memset(c->mem, 0, 4096);
    wr(c, USBINTR, 0);
    wr(c, USBCMD, CMD_GRESET);
    delay(6);
    wr(c, USBCMD, 0);
    delay(1);
    wr(c, USBCMD, CMD_HCRESET);
    for (int i = 0; i < 20 && (rd(c, USBCMD) & CMD_HCRESET); i++) {
        delay(1);
    }
    if (rd(c, USBCMD) & CMD_HCRESET) {
        klog("uhci: %x did not reset\n", c->io);
        return -1;
    }
    /* Schedule: every frame runs the interrupt queue heads, then control. */
    for (u32 i = 0; i < PORTS; i++) {
        volatile Qh *q = qh_at(c, M_QH_INT + i * (u32)sizeof(Qh));
        q->head = i + 1 < PORTS ? (phys_of(c, M_QH_INT + (i + 1) * (u32)sizeof(Qh)) | LP_QH)
                                : (phys_of(c, M_QH_CTRL) | LP_QH);
        q->elem = LP_T;
    }
    qh_at(c, M_QH_CTRL)->head = LP_T;
    qh_at(c, M_QH_CTRL)->elem = LP_T;
    for (u32 i = 0; i < 1024; i++) {
        c->frame[i] = phys_of(c, M_QH_INT) | LP_QH;
    }
    barrier();
    wr(c, USBSTS, 0x3F);
    arch_outl((u16)(c->io + FRBASEADD), (u32)c->frame_phys);
    wr(c, FRNUM, 0);
    arch_outb((u16)(c->io + SOFMOD), 0x40);
    wr(c, USBCMD, CMD_RS | CMD_CF | CMD_MAXP);
    delay(1);
    if (rd(c, USBSTS) & STS_HALTED) {
        klog("uhci: %x did not start\n", c->io);
        return -1;
    }
    klog("uhci: %u:%u.%u io %x\n", f->bus, f->dev, f->fn, c->io);
    return 0;
}

static int find_uhci(const PciFunc *f, void *ctx) {
    (void)ctx;
    if (f->class_code == 0x0C && f->subclass == 0x03 && f->prog_if == 0x00 && g_nctl < MAX_CTL) {
        if (setup(&g_ctl[g_nctl], f) == 0) {
            g_nctl++;
        }
    }
    return 0;
}

u32 uhci_init(void) {
    tweak_memset(g_ctl, 0, sizeof(g_ctl));
    g_nctl = 0;
    g_keyboards = g_mice = g_tablets = 0;
    pci_scan(find_uhci, 0);
    if (!g_nctl) {
        klog("uhci: none\n");
        return 0;
    }
    u8 addr = 1;
    for (u32 i = 0; i < g_nctl; i++) {
        for (u32 p = 0; p < PORTS; p++) {
            set_up_port(&g_ctl[i], p, addr++);
        }
    }
    g_ready = 1;
    const u32 n = g_keyboards + g_mice + g_tablets;
    klog("uhci: controllers=%u keyboards=%u mice=%u tablets=%u\n", g_nctl, g_keyboards, g_mice, g_tablets);
    return n;
}

void uhci_poll(void) {
    if (!g_ready) {
        return;
    }
    for (u32 i = 0; i < g_nctl; i++) {
        Ctl *c = &g_ctl[i];
        for (u32 p = 0; p < PORTS; p++) {
            Dev *d = &c->dev[p];
            if (d->kind == DEV_NONE || d->stopped) {
                continue;
            }
            volatile Td *t = td_at(c, M_TD_INT + p * (u32)sizeof(Td));
            barrier();
            const u32 st = t->ctrl;
            if (st & TD_ACTIVE) {
                continue;
            }
            if (st & TD_STALLED) {
                klog("uhci: port %u stalled; its reports stop\n", p + 1);
                d->stopped = 1;
                continue;
            }
            if (!(st & TD_ERRORS)) {
                u32 len = (st + 1) & 0x7FFu;
                if (len == 0x800u || len > 64) {
                    len = 0;
                }
                const u8 *r = c->mem + M_BUF_INT + p * 64u;
                if (len && d->kind == DEV_POINTER) {
                    hid_mouse_report_layout(&d->layout, r, len);
                } else if (len && d->kind == DEV_KEYBOARD) {
                    hid_keyboard_report(&d->kbd, r, len);
                }
                d->toggle ^= 1;
            }
            arm(c, p);
        }
    }
}

void uhci_counts(u32 *keyboards, u32 *mice, u32 *tablets) {
    *keyboards = g_keyboards;
    *mice = g_mice;
    *tablets = g_tablets;
}

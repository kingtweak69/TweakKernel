#include "kernel/drivers/xhci.h"

#include "kernel/platform/pc/pci.h"
#include "tweak/arch.h"
#include "tweak/console.h"
#include "tweak/hid.h"
#include "tweak/layout.h"
#include "tweak/pmm.h"
#include "tweak/string.h"
#include "tweak/timer.h"

/* xHCI 1.x host controller, polled (M12).
 *
 * Scope: USB keyboards and mice in boot protocol on root-hub ports. At boot
 * the driver takes the controller from the firmware, resets it, and for
 * every connected port resets the port, enables a slot, addresses the
 * device, reads its descriptors and, for a boot keyboard or mouse, selects
 * the configuration and opens the interrupt IN endpoint with a few
 * transfers queued. From then on the timer tick drains the event ring:
 * each completed report goes to the HID decoder (kernel/core/hid.c) and its
 * transfer is queued again. Other devices (including the USB stick the
 * firmware booted from) are addressed and left alone.
 *
 * Not handled: hubs, hot-plug after boot (port status changes are
 * ignored), interrupts/MSI, isochronous and bulk transfers, report-protocol
 * HID, and more than one event ring segment. Every ring is one 4 KiB page
 * (255 TRBs and a link TRB back to the start).
 *
 * The controller sees only pages this driver allocated for it. Event
 * fields from the controller (slot, endpoint, TRB pointer) are checked
 * against what was submitted before they are used. */

/* capability registers */
#define CAP_LENGTH 0x00
#define CAP_HCSPARAMS1 0x04
#define CAP_HCSPARAMS2 0x08
#define CAP_HCCPARAMS1 0x10
#define CAP_DBOFF 0x14
#define CAP_RTSOFF 0x18
/* operational registers */
#define OP_USBCMD 0x00
#define OP_USBSTS 0x04
#define OP_PAGESIZE 0x08
#define OP_CRCR 0x18
#define OP_DCBAAP 0x30
#define OP_CONFIG 0x38
#define OP_PORTSC 0x400
#define CMD_RS 1u
#define CMD_HCRST 2u
#define STS_HCH 1u
#define STS_CNR (1u << 11)
/* PORTSC */
#define PORT_CCS (1u << 0)
#define PORT_PED (1u << 1)
#define PORT_PR (1u << 4)
#define PORT_PP (1u << 9)
#define PORT_PRC (1u << 21)
#define PORT_CHANGES 0x00FE0000u
/* read-only and read-write-sticky bits: what a write must carry over */
#define PORT_KEEP 0x4E00FFE9u
/* interrupter 0 (runtime base + 0x20) */
#define IR_IMAN 0x20
#define IR_ERSTSZ 0x28
#define IR_ERSTBA 0x30
#define IR_ERDP 0x38

/* TRB types */
#define TRB_NORMAL 1u
#define TRB_SETUP 2u
#define TRB_DATA 3u
#define TRB_STATUS 4u
#define TRB_LINK 6u
#define TRB_ENABLE_SLOT 9u
#define TRB_ADDRESS 11u
#define TRB_CONFIG_EP 12u
#define TRB_EVALUATE 13u
#define TRB_EV_TRANSFER 32u
#define TRB_EV_COMMAND 33u
#define TRB_CYCLE 1u
#define TRB_TC (1u << 1)
#define TRB_ISP (1u << 2)
#define TRB_IOC (1u << 5)
#define TRB_IDT (1u << 6)
#define CC_SUCCESS 1u
#define CC_SHORT 13u

#define RING_TRBS 256u
#define MAX_DEVS 8
#define MAX_EPS 8
#define EP_INFLIGHT 8u
#define REPORT_SLOT 64u

typedef struct {
    u64 param;
    u32 status;
    u32 control;
} Trb;
_Static_assert(sizeof(Trb) == 16, "TRB");

typedef struct {
    Trb *t;
    u64 phys;
    u32 enq;
    u32 cycle;
} Ring;

typedef struct {
    u8 slot, dci, protocol, port;
    u16 mps;
    int dead;
    int seen; /* a report arrived (logged once) */
    Ring ring;
    u8 *buf;
    u64 buf_phys;
    HidKeyboard kbd;
} Endpoint;

typedef struct {
    volatile u8 *cap, *op, *rt, *db;
    u32 ctx_size;
    u32 max_slots;
    u32 ports;
    u64 *dcbaa;
    Ring cmd;
    Trb *ev;
    u64 ev_phys;
    u32 ev_deq;
    u32 ev_cycle;
    u8 *xfer;     /* control transfer data page */
    u64 xfer_phys;
    Endpoint eps[MAX_EPS];
    u32 neps;
    int ready;
    u32 keyboards, mice, devices;
} Xhci;

static Xhci g_x;

static u32 rd32(volatile u8 *b, u32 off) {
    return *(volatile u32 *)(b + off);
}
static void wr32(volatile u8 *b, u32 off, u32 v) {
    *(volatile u32 *)(b + off) = v;
}
static void wr64(volatile u8 *b, u32 off, u64 v) {
    wr32(b, off, (u32)v);
    wr32(b, off + 4, (u32)(v >> 32));
}

static void *dma_page(u64 *phys) {
    *phys = pmm_alloc();
    if (!*phys) {
        return 0;
    }
    void *p = arch_page_pointer(*phys, 1);
    tweak_memset(p, 0, TWEAK_PAGE_SIZE);
    return p;
}

static int ring_init(Ring *r) {
    r->t = dma_page(&r->phys);
    if (!r->t) {
        return -1;
    }
    r->enq = 0;
    r->cycle = 1;
    Trb *link = &r->t[RING_TRBS - 1];
    link->param = r->phys;
    link->control = (TRB_LINK << 10) | TRB_TC; /* cycle bit set when first reached */
    return 0;
}

/* Queues one TRB; returns its physical address. */
static u64 ring_push(Ring *r, u64 param, u32 status, u32 control) {
    Trb *t = &r->t[r->enq];
    u64 at = r->phys + (u64)r->enq * sizeof(Trb);
    t->param = param;
    t->status = status;
    __asm__ volatile("" ::: "memory");
    t->control = (control & ~TRB_CYCLE) | r->cycle; /* the cycle bit hands it over */
    if (++r->enq == RING_TRBS - 1) {
        Trb *link = &r->t[RING_TRBS - 1];
        link->control = (link->control & ~TRB_CYCLE) | r->cycle;
        r->enq = 0;
        r->cycle ^= 1;
    }
    return at;
}

static void doorbell(u32 slot, u32 target) {
    __asm__ volatile("" ::: "memory");
    wr32(g_x.db, slot * 4, target);
}

static void delay_ticks(u64 n) {
    timer_wait_ticks(n, 50000000ULL * n);
}

/* Takes the next event, or returns 0 when the ring is empty. */
static Trb *event_next(void) {
    Trb *e = &g_x.ev[g_x.ev_deq];
    if ((e->control & TRB_CYCLE) != g_x.ev_cycle) {
        return 0;
    }
    __asm__ volatile("" ::: "memory");
    if (++g_x.ev_deq == RING_TRBS) {
        g_x.ev_deq = 0;
        g_x.ev_cycle ^= 1;
    }
    return e;
}

static void event_ack(void) {
    wr64(g_x.rt, IR_ERDP, (g_x.ev_phys + (u64)g_x.ev_deq * sizeof(Trb)) | 8u); /* EHB */
}

/* Boot time: waits for the event that completes the TRB at `trb` (a
 * command, or the last TRB of a control transfer on slot/EP0). Returns the
 * completion code and fills *slot_out for commands. */
static int wait_event(u32 type, u64 trb, u32 slot, u32 *slot_out) {
    u64 deadline = timer_ticks() + 100; /* 1 s */
    for (u64 spin = 0; timer_ticks() < deadline && spin < 2000000000ULL; spin++) {
        Trb *e = event_next();
        if (!e) {
            arch_pause();
            continue;
        }
        u32 etype = (e->control >> 10) & 0x3F;
        u32 cc = e->status >> 24;
        u32 eslot = e->control >> 24;
        u64 ptr = e->param;
        event_ack();
        if (etype == type && type == TRB_EV_COMMAND && ptr == trb) {
            if (slot_out) {
                *slot_out = eslot;
            }
            return (int)cc;
        }
        if (etype == type && type == TRB_EV_TRANSFER && eslot == slot && ((e->control >> 16) & 0x1F) == 1) {
            /* Any event on EP0 ends the transfer: success on the status
             * stage, or an error on any stage. */
            if (ptr == trb || cc != CC_SUCCESS) {
                return (int)cc;
            }
        }
    }
    return -1;
}

static int command(u64 param, u32 control, u32 *slot_out) {
    u64 at = ring_push(&g_x.cmd, param, 0, control);
    doorbell(0, 0);
    return wait_event(TRB_EV_COMMAND, at, 0, slot_out);
}

/* Context `index` of an input (index 0 = input control) or output
 * context. */
static u32 *ctx(u8 *base, u32 index) {
    return (u32 *)(void *)(base + index * g_x.ctx_size);
}

/* A control transfer on EP0. data goes through the transfer page. */
static int control(u32 slot, Ring *ep0, u8 type, u8 req, u16 value, u16 index, u16 len) {
    u64 setup = (u64)type | ((u64)req << 8) | ((u64)value << 16) | ((u64)index << 32) | ((u64)len << 48);
    int in = (type & 0x80) != 0;
    u32 trt = len ? (in ? 3u : 2u) : 0u;
    ring_push(ep0, setup, 8, (TRB_SETUP << 10) | TRB_IDT | (trt << 16));
    if (len) {
        ring_push(ep0, g_x.xfer_phys, len, (TRB_DATA << 10) | (in ? (1u << 16) : 0));
    }
    u32 status_dir = (len && in) ? 0 : (1u << 16);
    u64 last = ring_push(ep0, 0, 0, (TRB_STATUS << 10) | TRB_IOC | status_dir);
    doorbell(slot, 1);
    int cc = wait_event(TRB_EV_TRANSFER, last, slot, 0);
    return cc == (int)CC_SUCCESS || cc == (int)CC_SHORT ? 0 : -1;
}

static int get_descriptor(u32 slot, Ring *ep0, u8 dtype, u16 len) {
    tweak_memset(g_x.xfer, 0, len);
    return control(slot, ep0, 0x80, 6, (u16)(dtype << 8), 0, len);
}

static u32 default_mps(u32 speed) {
    return speed == 2 ? 8 : speed == 1 ? 8 : speed == 3 ? 64 : 512;
}

static const char *speed_name(u32 speed) {
    return speed == 1 ? "full" : speed == 2 ? "low" : speed == 3 ? "high" : "super";
}

/* Opens the interrupt IN endpoint of a HID interface and queues reads. */
static int open_hid(u32 slot, u32 port, u32 speed, u8 *in, u64 in_phys, const HidIface *h) {
    if (g_x.neps == MAX_EPS) {
        return -1;
    }
    Endpoint *ep = &g_x.eps[g_x.neps];
    tweak_memset(ep, 0, sizeof(*ep));
    ep->slot = (u8)slot;
    ep->dci = (u8)((h->ep & 0x0F) * 2 + 1);
    ep->protocol = h->protocol;
    ep->port = (u8)port;
    ep->mps = h->max_packet > REPORT_SLOT ? REPORT_SLOT : h->max_packet;
    ep->buf = dma_page(&ep->buf_phys);
    if (!ep->buf || ring_init(&ep->ring) != 0) {
        return -1;
    }
    /* The slot's context entries cover its highest endpoint so far. */
    u32 entries = ep->dci;
    for (u32 i = 0; i < g_x.neps; i++) {
        if (g_x.eps[i].slot == slot && g_x.eps[i].dci > entries) {
            entries = g_x.eps[i].dci;
        }
    }
    tweak_memset(in, 0, TWEAK_PAGE_SIZE);
    ctx(in, 0)[1] = 1u | (1u << ep->dci); /* add slot + this endpoint */
    u32 *sc = ctx(in, 1);
    sc[0] = (speed << 20) | (entries << 27);
    sc[1] = port << 16;
    u32 *ec = ctx(in, 1 + ep->dci);
    ec[0] = (u32)hid_xhci_interval(speed, h->interval) << 16;
    ec[1] = (3u << 1) | (7u << 3) | ((u32)h->max_packet << 16); /* CErr 3, interrupt IN */
    ec[2] = (u32)ep->ring.phys | 1u;
    ec[3] = (u32)(ep->ring.phys >> 32);
    ec[4] = h->max_packet | ((u32)h->max_packet << 16); /* average TRB length, max ESIT payload */
    if (command(in_phys, (TRB_CONFIG_EP << 10) | (slot << 24), 0) != (int)CC_SUCCESS) {
        return -1;
    }
    for (u32 i = 0; i < EP_INFLIGHT; i++) {
        ring_push(&ep->ring, ep->buf_phys + i * REPORT_SLOT, ep->mps, (TRB_NORMAL << 10) | TRB_IOC | TRB_ISP);
    }
    doorbell(slot, ep->dci);
    g_x.neps++;
    return 0;
}

/* Brings up the device on a connected port. */
static void port_device(u32 port) {
    u32 off = OP_PORTSC + 0x10 * (port - 1);
    u32 sc = rd32(g_x.op, off);
    if (!(sc & PORT_PED)) {
        /* USB2 ports need a reset to enable; USB3 ports train by themselves. */
        wr32(g_x.op, off, (sc & PORT_KEEP) | PORT_PR);
        u64 deadline = timer_ticks() + 20;
        while (!(rd32(g_x.op, off) & PORT_PRC) && timer_ticks() < deadline) {
            arch_pause();
        }
        sc = rd32(g_x.op, off);
        wr32(g_x.op, off, (sc & PORT_KEEP) | (sc & PORT_CHANGES)); /* acknowledge */
        delay_ticks(2);
        sc = rd32(g_x.op, off);
        if (!(sc & PORT_PED)) {
            klog("usb: port %u did not enable (portsc=%x)\n", port, sc);
            return;
        }
    }
    u32 speed = (sc >> 10) & 0xF;
    u32 slot = 0;
    if (command(0, TRB_ENABLE_SLOT << 10, &slot) != (int)CC_SUCCESS || slot == 0 || slot > g_x.max_slots) {
        klog("usb: port %u: no slot\n", port);
        return;
    }
    u64 out_phys, in_phys;
    u8 *out = dma_page(&out_phys);
    u8 *in = dma_page(&in_phys);
    Ring ep0;
    if (!out || !in || ring_init(&ep0) != 0) {
        return;
    }
    g_x.dcbaa[slot] = out_phys;
    u32 mps = default_mps(speed);
    ctx(in, 0)[1] = 3u; /* add slot and EP0 */
    ctx(in, 1)[0] = (speed << 20) | (1u << 27);
    ctx(in, 1)[1] = port << 16;
    u32 *e0 = ctx(in, 2);
    e0[1] = (3u << 1) | (4u << 3) | (mps << 16); /* CErr 3, control */
    e0[2] = (u32)ep0.phys | 1u;
    e0[3] = (u32)(ep0.phys >> 32);
    e0[4] = 8;
    if (command(in_phys, (TRB_ADDRESS << 10) | (slot << 24), 0) != (int)CC_SUCCESS) {
        klog("usb: port %u: address device failed\n", port);
        return;
    }
    g_x.devices++;
    if (get_descriptor(slot, &ep0, 1, 8) != 0) {
        klog("usb: port %u: no device descriptor\n", port);
        return;
    }
    u32 mps0 = speed >= 4 ? (1u << (g_x.xfer[7] & 15)) : g_x.xfer[7];
    if (mps0 && mps0 != mps) {
        /* full-speed devices may use 8..64: tell the controller */
        tweak_memset(in, 0, TWEAK_PAGE_SIZE);
        ctx(in, 0)[1] = 2u;
        e0 = ctx(in, 2);
        e0[1] = (3u << 1) | (4u << 3) | (mps0 << 16);
        e0[2] = (u32)ep0.phys | 1u;
        e0[3] = (u32)(ep0.phys >> 32);
        e0[4] = 8;
        if (command(in_phys, (TRB_EVALUATE << 10) | (slot << 24), 0) != (int)CC_SUCCESS) {
            klog("usb: port %u: evaluate context failed\n", port);
            return;
        }
    }
    if (get_descriptor(slot, &ep0, 1, 18) != 0) {
        return;
    }
    u16 vid = (u16)(g_x.xfer[8] | (g_x.xfer[9] << 8));
    u16 pid = (u16)(g_x.xfer[10] | (g_x.xfer[11] << 8));
    if (get_descriptor(slot, &ep0, 2, 9) != 0) {
        return;
    }
    u32 total = (u32)g_x.xfer[2] | ((u32)g_x.xfer[3] << 8);
    if (total < 9) {
        return;
    }
    if (total > 1024) {
        total = 1024;
    }
    if (get_descriptor(slot, &ep0, 2, (u16)total) != 0) {
        return;
    }
    HidIface hid[HID_MAX_IFACES];
    int n = hid_parse_config(g_x.xfer, total, hid, HID_MAX_IFACES);
    if (n <= 0) {
        klog("usb: port %u %s-speed %04x:%04x, not a boot keyboard or mouse\n", port, speed_name(speed), vid, pid);
        return;
    }
    if (control(slot, &ep0, 0x00, 9, hid[0].config, 0, 0) != 0) { /* SET_CONFIGURATION */
        klog("usb: port %u: set configuration failed\n", port);
        return;
    }
    for (int i = 0; i < n; i++) {
        control(slot, &ep0, 0x21, 0x0B, 0, hid[i].iface, 0); /* SET_PROTOCOL boot */
        if (hid[i].protocol == HID_PROTO_KEYBOARD) {
            control(slot, &ep0, 0x21, 0x0A, 0, hid[i].iface, 0); /* SET_IDLE: report on change only */
        }
        if (open_hid(slot, port, speed, in, in_phys, &hid[i]) != 0) {
            klog("usb: port %u: endpoint %x failed\n", port, hid[i].ep);
            continue;
        }
        int kbd = hid[i].protocol == HID_PROTO_KEYBOARD;
        g_x.keyboards += kbd;
        g_x.mice += !kbd;
        klog("usb: port %u %s-speed %04x:%04x %s ep %x mps %u interval %u\n", port, speed_name(speed), vid, pid,
             kbd ? "keyboard" : "mouse", hid[i].ep, hid[i].max_packet, hid[i].interval);
    }
}

/* Takes the controller from the firmware (USB legacy support capability). */
static void bios_handoff(void) {
    u32 hcc = rd32(g_x.cap, CAP_HCCPARAMS1);
    u32 off = (hcc >> 16) * 4;
    for (u32 guard = 0; off && guard < 64; guard++) {
        u32 v = rd32(g_x.cap, off);
        if ((v & 0xFF) == 1) {
            if (v & (1u << 16)) {
                wr32(g_x.cap, off, v | (1u << 24)); /* OS owned */
                u64 deadline = timer_ticks() + 100;
                while ((rd32(g_x.cap, off) & (1u << 16)) && timer_ticks() < deadline) {
                    arch_pause();
                }
            }
            /* No SMIs from the controller; clear their status. */
            wr32(g_x.cap, off + 4, (rd32(g_x.cap, off + 4) & 0xE0000000u));
            return;
        }
        u32 next = (v >> 8) & 0xFF;
        off = next ? off + next * 4 : 0;
    }
}

static int setup(const PciFunc *f) {
    g_x.cap = pci_map_bar(f, 0, 16);
    if (!g_x.cap) {
        klog("xhci: %u:%u.%u no usable BAR0\n", f->bus, f->dev, f->fn);
        return -1;
    }
    pci_enable_dma(f);
    u32 caplen = rd32(g_x.cap, CAP_LENGTH) & 0xFF;
    u32 hcs1 = rd32(g_x.cap, CAP_HCSPARAMS1);
    u32 hcs2 = rd32(g_x.cap, CAP_HCSPARAMS2);
    u32 hcc = rd32(g_x.cap, CAP_HCCPARAMS1);
    u32 dboff = rd32(g_x.cap, CAP_DBOFF) & ~3u;
    u32 rtsoff = rd32(g_x.cap, CAP_RTSOFF) & ~0x1Fu;
    g_x.ports = hcs1 >> 24;
    g_x.max_slots = (hcs1 & 0xFF) < 16 ? (hcs1 & 0xFF) : 16;
    g_x.ctx_size = (hcc & 4) ? 64 : 32;
    if (caplen < 0x20 || caplen + OP_PORTSC + 0x10 * g_x.ports > 16 * TWEAK_PAGE_SIZE ||
        dboff + 4 * 256 > 16 * TWEAK_PAGE_SIZE || rtsoff + IR_ERDP + 8 > 16 * TWEAK_PAGE_SIZE || g_x.max_slots == 0) {
        klog("xhci: register layout outside the mapped window\n");
        return -1;
    }
    g_x.op = g_x.cap + caplen;
    g_x.rt = g_x.cap + rtsoff;
    g_x.db = g_x.cap + dboff;
    if (!(rd32(g_x.op, OP_PAGESIZE) & 1)) {
        klog("xhci: no 4 KiB page size\n");
        return -1;
    }
    bios_handoff();
    /* Stop and reset. */
    wr32(g_x.op, OP_USBCMD, rd32(g_x.op, OP_USBCMD) & ~CMD_RS);
    u64 deadline = timer_ticks() + 10;
    while (!(rd32(g_x.op, OP_USBSTS) & STS_HCH) && timer_ticks() < deadline) {
        arch_pause();
    }
    wr32(g_x.op, OP_USBCMD, CMD_HCRST);
    deadline = timer_ticks() + 100;
    while ((rd32(g_x.op, OP_USBCMD) & CMD_HCRST || rd32(g_x.op, OP_USBSTS) & STS_CNR) && timer_ticks() < deadline) {
        arch_pause();
    }
    if (rd32(g_x.op, OP_USBSTS) & STS_CNR) {
        klog("xhci: controller did not come out of reset\n");
        return -1;
    }
    /* Device context array, scratchpad, command ring, event ring. */
    u64 dcbaa_phys, erst_phys;
    g_x.dcbaa = dma_page(&dcbaa_phys);
    u64 *erst = dma_page(&erst_phys);
    g_x.ev = dma_page(&g_x.ev_phys);
    g_x.xfer = dma_page(&g_x.xfer_phys);
    if (!g_x.dcbaa || !erst || !g_x.ev || !g_x.xfer || ring_init(&g_x.cmd) != 0) {
        return -1;
    }
    u32 scratch = ((hcs2 >> 27) & 0x1F) | (((hcs2 >> 21) & 0x1F) << 5);
    if (scratch) {
        u64 arr_phys;
        u64 *arr = dma_page(&arr_phys);
        if (!arr || scratch > 512) {
            return -1;
        }
        for (u32 i = 0; i < scratch; i++) {
            if (!dma_page(&arr[i])) {
                return -1;
            }
        }
        g_x.dcbaa[0] = arr_phys;
    }
    wr32(g_x.op, OP_CONFIG, g_x.max_slots);
    wr64(g_x.op, OP_DCBAAP, dcbaa_phys);
    wr64(g_x.op, OP_CRCR, g_x.cmd.phys | 1u);
    erst[0] = g_x.ev_phys;
    erst[1] = RING_TRBS;
    g_x.ev_deq = 0;
    g_x.ev_cycle = 1;
    wr32(g_x.rt, IR_ERSTSZ, 1);
    wr64(g_x.rt, IR_ERDP, g_x.ev_phys);
    wr64(g_x.rt, IR_ERSTBA, erst_phys);
    wr32(g_x.rt, IR_IMAN, 1); /* clear a pending flag; interrupts stay off (no INTE) */
    wr32(g_x.op, OP_USBCMD, CMD_RS);
    deadline = timer_ticks() + 10;
    while ((rd32(g_x.op, OP_USBSTS) & STS_HCH) && timer_ticks() < deadline) {
        arch_pause();
    }
    klog("xhci: %u:%u.%u ports=%u slots=%u context=%u scratchpad=%u\n", f->bus, f->dev, f->fn, g_x.ports,
         g_x.max_slots, g_x.ctx_size, scratch);
    /* Power the ports and give devices time to connect. */
    for (u32 p = 1; p <= g_x.ports; p++) {
        u32 off = OP_PORTSC + 0x10 * (p - 1);
        u32 sc = rd32(g_x.op, off);
        if (!(sc & PORT_PP)) {
            wr32(g_x.op, off, (sc & PORT_KEEP) | PORT_PP);
        }
    }
    delay_ticks(10);
    for (u32 p = 1; p <= g_x.ports; p++) {
        if (rd32(g_x.op, OP_PORTSC + 0x10 * (p - 1)) & PORT_CCS) {
            port_device(p);
        }
    }
    /* Drop whatever the bring-up left on the event ring (port changes). */
    while (event_next()) {
    }
    event_ack();
    g_x.ready = 1;
    return 0;
}

static PciFunc g_found;

static int copy_xhci(const PciFunc *f, void *ctx) {
    (void)ctx;
    if (f->class_code == 0x0C && f->subclass == 0x03 && f->prog_if == 0x30) {
        g_found = *f;
        return 1;
    }
    return 0;
}

u32 xhci_init(void) {
    tweak_memset(&g_x, 0, sizeof(g_x));
    tweak_memset(&g_found, 0, sizeof(g_found));
    pci_scan(copy_xhci, 0);
    if (!g_found.vendor) {
        klog("xhci: none\n");
        return 0;
    }
    if (setup(&g_found) != 0) {
        g_x.ready = 0;
        return 0;
    }
    klog("usb: devices=%u keyboards=%u mice=%u\n", g_x.devices, g_x.keyboards, g_x.mice);
    return 1;
}

static Endpoint *endpoint_of(u32 slot, u32 dci) {
    for (u32 i = 0; i < g_x.neps; i++) {
        if (g_x.eps[i].slot == slot && g_x.eps[i].dci == dci) {
            return &g_x.eps[i];
        }
    }
    return 0;
}

void xhci_poll(void) {
    if (!g_x.ready) {
        return;
    }
    int any = 0;
    for (u32 budget = 0; budget < RING_TRBS; budget++) {
        Trb *e = event_next();
        if (!e) {
            break;
        }
        any = 1;
        u32 type = (e->control >> 10) & 0x3F;
        if (type != TRB_EV_TRANSFER) {
            continue; /* port status changes: no hot-plug yet */
        }
        Endpoint *ep = endpoint_of(e->control >> 24, (e->control >> 16) & 0x1F);
        u64 ptr = e->param;
        u32 cc = e->status >> 24;
        if (!ep || ep->dead || ptr < ep->ring.phys || ptr >= ep->ring.phys + (RING_TRBS - 1) * sizeof(Trb) ||
            (ptr & 15)) {
            continue;
        }
        const Trb *done = &ep->ring.t[(ptr - ep->ring.phys) / sizeof(Trb)];
        u64 buf = done->param;
        if (buf < ep->buf_phys || buf >= ep->buf_phys + EP_INFLIGHT * REPORT_SLOT) {
            continue;
        }
        if (cc != CC_SUCCESS && cc != CC_SHORT) {
            klog("usb: port %u endpoint %u stopped (completion %u)\n", ep->port, ep->dci, cc);
            ep->dead = 1;
            continue;
        }
        u32 residual = e->status & 0xFFFFFF;
        u32 len = residual < ep->mps ? ep->mps - residual : 0;
        const u8 *report = ep->buf + (buf - ep->buf_phys);
        if (!ep->seen && len) {
            ep->seen = 1;
            klog("usb: port %u first %s report\n", ep->port, ep->protocol == HID_PROTO_KEYBOARD ? "keyboard" : "mouse");
        }
        if (ep->protocol == HID_PROTO_KEYBOARD) {
            hid_keyboard_report(&ep->kbd, report, len);
        } else {
            hid_mouse_report(report, len);
        }
        ring_push(&ep->ring, buf, ep->mps, (TRB_NORMAL << 10) | TRB_IOC | TRB_ISP);
        doorbell(ep->slot, ep->dci);
    }
    if (any) {
        event_ack();
    }
}

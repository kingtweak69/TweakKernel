#include "kernel/drivers/xhci.h"

#include "kernel/platform/pc/pci.h"
#include "tweak/arch.h"
#include "tweak/console.h"
#include "tweak/hid.h"
#include "tweak/layout.h"
#include "tweak/pmm.h"
#include "tweak/string.h"
#include "tweak/timer.h"

/* xHCI 1.x host controller, polled (M12; hubs and hot-plug in M13).
 *
 * Scope: USB keyboards and mice in boot protocol, on root ports or behind
 * USB 2.0/1.1 hubs (up to five tiers), plugged in at boot or later.
 *
 * Everything after the controller reset runs from the timer tick
 * (xhci_poll, interrupt context), so nothing may wait. Device work is done
 * by jobs, run one at a time from a queue: "root port N changed", "port N of
 * hub H changed". A job is a coroutine (protothread style: a switch over
 * the line it stopped at, its state in `J`) that submits a command or a
 * control transfer, gives up, and continues when the event ring delivers
 * the completion; every wait has a deadline. Both job kinds end in the same
 * enumeration: enable a slot, address the device (with route string and
 * transaction translator for devices behind hubs), read its descriptors,
 * and set up a boot keyboard, mouse or hub. A hub gets its ports powered
 * and its status-change endpoint opened; its change reports queue hub jobs.
 * Port status change events on root ports queue root jobs. A disconnect
 * releases a keyboard's held keys, then disables the slots of the device
 * and everything behind it and frees their pages. At boot, xhci_init queues
 * a job per root port and xhci_settle waits for the queue to drain.
 *
 * Not handled: USB 3 hubs (their USB 2 half works), interrupts/MSI,
 * isochronous and bulk transfers, report-protocol HID. Every ring is one
 * 4 KiB page (255 TRBs and a link TRB back to the start).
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
#define TRB_DISABLE_SLOT 10u
#define TRB_ADDRESS 11u
#define TRB_CONFIG_EP 12u
#define TRB_EVALUATE 13u
#define TRB_RESET_EP 14u
#define TRB_SET_DEQ 16u
#define TRB_EV_TRANSFER 32u
#define TRB_EV_COMMAND 33u
#define TRB_EV_PORT 34u
#define TRB_CYCLE 1u
#define TRB_TC (1u << 1)
#define TRB_ISP (1u << 2)
#define TRB_IOC (1u << 5)
#define TRB_IDT (1u << 6)
#define CC_SUCCESS 1u
#define CC_SHORT 13u
#define CC_STALL 6u

/* hub class requests and features (USB 2.0 ch. 11) */
#define HUB_PORT_RESET 4u
#define HUB_PORT_POWER 8u
#define HUB_C_PORT_CONNECTION 16u
#define HUB_C_PORT_RESET 20u
#define HUB_PS_CONNECTION 1u
#define HUB_PS_ENABLE 2u
#define HUB_PC_RESET 0x10u

#define RING_TRBS 256u
#define MAX_DEVS 16
#define MAX_EPS 16
#define EP_INFLIGHT 8u
#define REPORT_SLOT 64u
#define JOB_QUEUE 64u
#define OP_TIMEOUT 200 /* ticks: 2 s for a command or transfer */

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
    int used;
    u8 slot, speed, root_port, depth;
    int parent;   /* index of the hub it hangs off, -1 on a root port */
    u8 port;      /* its port on that hub (root port number when parent < 0) */
    u32 route;
    u8 tt_slot, tt_port;
    u8 hub_ports; /* nonzero: a hub */
    u8 kind;      /* HID_PROTO_* of the first interface opened, 0 none */
    Ring ep0;
    u8 *in, *out;
    u64 in_phys, out_phys;
} Dev;

typedef struct {
    int used;
    int dev;
    u8 slot, dci, protocol;
    u16 mps;
    int dead;
    int counted; /* in g_x.keyboards/mice/hubs */
    int seen;    /* a report arrived (logged once) */
    Ring ring;
    u8 *buf;
    u64 buf_phys;
    HidKeyboard kbd;
} Endpoint;

enum { JOB_ROOT = 1, JOB_HUB = 2 };
enum { OP_NONE, OP_CMD, OP_XFER, OP_DELAY };

typedef struct {
    u8 kind;
    u8 dev; /* the hub (JOB_HUB) */
    u8 port;
} Job;

/* The running job: where it stopped, what it waits for, its variables. */
static struct {
    int active;
    Job j;
    int line;
    int op;
    u64 trb;      /* the TRB whose completion ends the wait */
    u32 slot;     /* the slot of a transfer wait */
    u64 deadline;
    int cc;       /* completion code; -1 timed out */
    u32 ev_slot;  /* slot id of a command completion */
    /* enumeration */
    int d;        /* index of the device being brought up */
    int parent;
    u8 port, speed;
    u32 route;
    u32 sc;
    u16 status, change;
    u32 i, k, tries, total;
    u16 vid, pid;
    int nif;
    HidIface ifs[HID_MAX_IFACES];
    UsbHub hub;
} J;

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
    u8 *xfer; /* control transfer data page (jobs run one at a time) */
    u64 xfer_phys;
    Dev devs[MAX_DEVS];
    Endpoint eps[MAX_EPS];
    Job queue[JOB_QUEUE];
    u32 qhead, qcount;
    int ready;
    u32 keyboards, mice, hubs, devices;
    u32 connects, disconnects;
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

static void free_page(u64 *phys) {
    if (*phys) {
        pmm_free(*phys);
        *phys = 0;
    }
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

/* Context `index` of an input (index 0 = input control) or output
 * context. */
static u32 *ctx(u8 *base, u32 index) {
    return (u32 *)(void *)(base + index * g_x.ctx_size);
}

static u32 portsc_off(u32 port) {
    return OP_PORTSC + 0x10 * (port - 1);
}

static u32 default_mps(u32 speed) {
    return speed == 2 ? 8 : speed == 1 ? 8 : speed == 3 ? 64 : 512;
}

static const char *speed_name(u32 speed) {
    return speed == 1 ? "full" : speed == 2 ? "low" : speed == 3 ? "high" : "super";
}

/* "6" for a root port, "6.2.1" behind hubs. */
static void where(const Dev *d, char *out, u32 cap) {
    u32 n = 0;
    u32 parts[6];
    parts[n++] = d->root_port;
    for (u32 t = 0; t < d->depth && n < 6; t++) {
        parts[n++] = (d->route >> (4 * t)) & 0xF;
    }
    u32 o = 0;
    for (u32 i = 0; i < n && o + 4 < cap; i++) {
        if (i) {
            out[o++] = '.';
        }
        u32 v = parts[i];
        if (v >= 100) {
            out[o++] = (char)('0' + v / 100);
        }
        if (v >= 10) {
            out[o++] = (char)('0' + v / 10 % 10);
        }
        out[o++] = (char)('0' + v % 10);
    }
    out[o] = 0;
}

/* ------------------------------------------------------------ jobs */

static void job_queue(u8 kind, u8 dev, u8 port) {
    for (u32 i = 0; i < g_x.qcount; i++) {
        Job *q = &g_x.queue[(g_x.qhead + i) % JOB_QUEUE];
        if (q->kind == kind && q->dev == dev && q->port == port) {
            return; /* already waiting */
        }
    }
    if (g_x.qcount == JOB_QUEUE) {
        return;
    }
    Job *q = &g_x.queue[(g_x.qhead + g_x.qcount) % JOB_QUEUE];
    q->kind = kind;
    q->dev = dev;
    q->port = port;
    g_x.qcount++;
}

static void wait_cmd(u64 param, u32 control) {
    J.trb = ring_push(&g_x.cmd, param, 0, control);
    J.op = OP_CMD;
    J.deadline = timer_ticks() + OP_TIMEOUT;
    doorbell(0, 0);
}

/* A control transfer on a device's EP0; data goes through g_x.xfer. */
static void wait_xfer(Dev *d, u8 type, u8 req, u16 value, u16 index, u16 len) {
    u64 setup = (u64)type | ((u64)req << 8) | ((u64)value << 16) | ((u64)index << 32) | ((u64)len << 48);
    int in = (type & 0x80) != 0;
    u32 trt = len ? (in ? 3u : 2u) : 0u;
    if (len && in) {
        tweak_memset(g_x.xfer, 0, len);
    }
    ring_push(&d->ep0, setup, 8, (TRB_SETUP << 10) | TRB_IDT | (trt << 16));
    if (len) {
        ring_push(&d->ep0, g_x.xfer_phys, len, (TRB_DATA << 10) | (in ? (1u << 16) : 0));
    }
    u32 status_dir = (len && in) ? 0 : (1u << 16);
    J.trb = ring_push(&d->ep0, 0, 0, (TRB_STATUS << 10) | TRB_IOC | status_dir);
    J.slot = d->slot;
    J.op = OP_XFER;
    J.deadline = timer_ticks() + OP_TIMEOUT;
    doorbell(d->slot, 1);
}

static void wait_ticks(u64 n) {
    J.op = OP_DELAY;
    J.deadline = timer_ticks() + n;
}

static int ok(void) {
    return J.cc == (int)CC_SUCCESS || J.cc == (int)CC_SHORT;
}

/* Coroutine helpers: submit, remember the line, return; resume there. */
#define BEGIN switch (J.line) { case 0:
#define AWAIT(submit)                                                                                                  \
    do {                                                                                                               \
        submit;                                                                                                        \
        J.line = __LINE__;                                                                                             \
        return 0;                                                                                                      \
    case __LINE__:;                                                                                                    \
    } while (0)
#define END }

static u32 *counter(u8 protocol) {
    return protocol == HID_PROTO_KEYBOARD ? &g_x.keyboards : protocol == HID_PROTO_MOUSE ? &g_x.mice : &g_x.hubs;
}

static void ep_close(Endpoint *ep) {
    if (ep->protocol == HID_PROTO_KEYBOARD) {
        hid_keyboard_release(&ep->kbd); /* no key stays held */
    }
    if (ep->counted) {
        (*counter(ep->protocol))--;
    }
    free_page(&ep->ring.phys);
    free_page(&ep->buf_phys);
    tweak_memset(ep, 0, sizeof(*ep));
}

/* Forgets a device's endpoints and pages (its slot is disabled by the job). */
static void dev_forget(int i) {
    Dev *d = &g_x.devs[i];
    for (u32 e = 0; e < MAX_EPS; e++) {
        if (g_x.eps[e].used && g_x.eps[e].dev == i) {
            ep_close(&g_x.eps[e]);
        }
    }
    if (d->slot) {
        g_x.dcbaa[d->slot] = 0;
    }
    free_page(&d->ep0.phys);
    free_page(&d->in_phys);
    free_page(&d->out_phys);
    tweak_memset(d, 0, sizeof(*d));
    d->parent = -1;
    g_x.devices--;
}

static int dev_at(int parent, u8 port) {
    for (int i = 0; i < MAX_DEVS; i++) {
        if (g_x.devs[i].used && g_x.devs[i].parent == parent && g_x.devs[i].port == port) {
            return i;
        }
    }
    return -1;
}

/* A device under `top` (or top itself) that has no children left, so the
 * tree is torn down from the leaves. */
static int leaf_under(int top) {
    for (int i = 0; i < MAX_DEVS; i++) {
        if (!g_x.devs[i].used) {
            continue;
        }
        int a = i;
        while (a >= 0 && a != top) {
            a = g_x.devs[a].parent;
        }
        if (a != top) {
            continue;
        }
        int has_child = 0;
        for (int c = 0; c < MAX_DEVS; c++) {
            has_child |= g_x.devs[c].used && g_x.devs[c].parent == i;
        }
        if (!has_child) {
            return i;
        }
    }
    return -1;
}

static int open_endpoint(int di, const HidIface *h) {
    Dev *d = &g_x.devs[di];
    u32 e = 0;
    while (e < MAX_EPS && g_x.eps[e].used) {
        e++;
    }
    if (e == MAX_EPS) {
        return -1;
    }
    Endpoint *ep = &g_x.eps[e];
    tweak_memset(ep, 0, sizeof(*ep));
    ep->dev = di;
    ep->slot = d->slot;
    ep->dci = (u8)((h->ep & 0x0F) * 2 + 1);
    ep->protocol = h->protocol;
    ep->mps = h->max_packet > REPORT_SLOT ? REPORT_SLOT : h->max_packet;
    ep->buf = dma_page(&ep->buf_phys);
    if (!ep->buf || ring_init(&ep->ring) != 0) {
        free_page(&ep->buf_phys);
        free_page(&ep->ring.phys);
        return -1;
    }
    ep->used = 1;
    /* The slot's context entries cover its highest endpoint so far. */
    u32 entries = ep->dci;
    for (u32 i = 0; i < MAX_EPS; i++) {
        if (g_x.eps[i].used && g_x.eps[i].dev == di && g_x.eps[i].dci > entries) {
            entries = g_x.eps[i].dci;
        }
    }
    u8 *in = d->in;
    tweak_memset(in, 0, TWEAK_PAGE_SIZE);
    ctx(in, 0)[1] = 1u | (1u << ep->dci); /* add slot + this endpoint */
    u32 *sc = ctx(in, 1);
    sc[0] = d->route | ((u32)d->speed << 20) | (entries << 27) | (d->hub_ports ? (1u << 26) : 0);
    sc[1] = ((u32)d->root_port << 16) | ((u32)d->hub_ports << 24);
    sc[2] = d->tt_slot | ((u32)d->tt_port << 8) | (d->hub_ports ? ((u32)J.hub.think_time & 3) << 16 : 0);
    u32 *ec = ctx(in, 1 + ep->dci);
    ec[0] = (u32)hid_xhci_interval(d->speed, h->interval) << 16;
    ec[1] = (3u << 1) | (7u << 3) | ((u32)h->max_packet << 16); /* CErr 3, interrupt IN */
    ec[2] = (u32)ep->ring.phys | 1u;
    ec[3] = (u32)(ep->ring.phys >> 32);
    ec[4] = h->max_packet | ((u32)h->max_packet << 16); /* average TRB length, max ESIT payload */
    return (int)e;
}

static void start_reads(Endpoint *ep) {
    ep->counted = 1;
    (*counter(ep->protocol))++;
    for (u32 i = 0; i < EP_INFLIGHT; i++) {
        ring_push(&ep->ring, ep->buf_phys + i * REPORT_SLOT, ep->mps, (TRB_NORMAL << 10) | TRB_IOC | TRB_ISP);
    }
    doorbell(ep->slot, ep->dci);
}

/* Runs the current job until it waits (returns 0) or ends (returns 1). */
static int job_run(void) {
    Dev *d;
    char loc[24];
    BEGIN;
    if (J.j.kind == JOB_ROOT) {
        /* ---- root port: connect, disconnect, or nothing new ---- */
        J.port = J.j.port;
        J.sc = rd32(g_x.op, portsc_off(J.port));
        wr32(g_x.op, portsc_off(J.port), (J.sc & PORT_KEEP) | (J.sc & PORT_CHANGES)); /* acknowledge */
        J.parent = -1;
        J.d = dev_at(-1, J.port);
        if (!(J.sc & PORT_CCS)) {
            goto disconnect;
        }
        if (J.d >= 0) {
            if (!(J.sc & (1u << 17))) {
                return 1;
            }
            goto disconnect; /* unplugged and plugged in between two looks */
        }
        if (!(J.sc & PORT_PED)) {
            /* USB 2 ports need a reset to enable; USB 3 ports train by themselves. */
            wr32(g_x.op, portsc_off(J.port), (J.sc & PORT_KEEP) | PORT_PR);
            for (J.tries = 0; J.tries < 20 && !(rd32(g_x.op, portsc_off(J.port)) & PORT_PRC); J.tries++) {
                AWAIT(wait_ticks(1));
            }
            J.sc = rd32(g_x.op, portsc_off(J.port));
            wr32(g_x.op, portsc_off(J.port), (J.sc & PORT_KEEP) | (J.sc & PORT_CHANGES));
            AWAIT(wait_ticks(2)); /* reset recovery */
            J.sc = rd32(g_x.op, portsc_off(J.port));
            if (!(J.sc & PORT_PED)) {
                klog("usb: port %u did not enable (portsc=%x)\n", J.port, J.sc);
                return 1;
            }
        }
        J.speed = (u8)((J.sc >> 10) & 0xF);
        J.route = 0;
        goto enumerate;
    }

    /* ---- hub port: read and acknowledge its status ---- */
    J.parent = J.j.dev;
    J.port = J.j.port;
    if (!g_x.devs[J.parent].used || !g_x.devs[J.parent].hub_ports || J.port > g_x.devs[J.parent].hub_ports) {
        return 1;
    }
    AWAIT(wait_xfer(&g_x.devs[J.parent], 0xA3, 0, 0, J.port, 4)); /* GET_STATUS(port) */
    if (!ok()) {
        return 1;
    }
    J.status = (u16)(g_x.xfer[0] | (g_x.xfer[1] << 8));
    J.change = (u16)(g_x.xfer[2] | (g_x.xfer[3] << 8));
    for (J.k = 0; J.k < 5; J.k++) {
        if (J.change & (1u << J.k)) {
            AWAIT(wait_xfer(&g_x.devs[J.parent], 0x23, 1, (u16)(HUB_C_PORT_CONNECTION + J.k), J.port, 0));
        }
    }
    J.d = dev_at(J.parent, J.port);
    if (!(J.status & HUB_PS_CONNECTION)) {
        goto disconnect;
    }
    if (J.d >= 0) {
        if (!(J.change & 1)) {
            return 1;
        }
        /* reconnected before we saw it go: start over */
        goto disconnect;
    }
    AWAIT(wait_xfer(&g_x.devs[J.parent], 0x23, 3, HUB_PORT_RESET, J.port, 0)); /* SET_FEATURE(PORT_RESET) */
    for (J.tries = 0; J.tries < 30; J.tries++) {
        AWAIT(wait_ticks(1));
        AWAIT(wait_xfer(&g_x.devs[J.parent], 0xA3, 0, 0, J.port, 4));
        J.status = (u16)(g_x.xfer[0] | (g_x.xfer[1] << 8));
        J.change = (u16)(g_x.xfer[2] | (g_x.xfer[3] << 8));
        if (ok() && (J.change & HUB_PC_RESET)) {
            break;
        }
    }
    AWAIT(wait_xfer(&g_x.devs[J.parent], 0x23, 1, HUB_C_PORT_RESET, J.port, 0));
    AWAIT(wait_ticks(2)); /* reset recovery */
    if (!(J.status & HUB_PS_ENABLE)) {
        klog("usb: hub port %u did not enable (status=%x)\n", J.port, J.status);
        return 1;
    }
    J.speed = (u8)usb_hub_port_speed(J.status);
    J.route = usb_child_route(g_x.devs[J.parent].route, g_x.devs[J.parent].depth, J.port);
    if (J.route == ~0u) {
        klog("usb: hub tree too deep\n");
        return 1;
    }
    goto enumerate;

disconnect:
    /* ---- tear down the device on this port and everything behind it ---- */
    if (J.d < 0) {
        return 1;
    }
    J.k = (u32)J.d;
    for (;;) {
        J.d = leaf_under((int)J.k);
        if (J.d < 0) {
            break;
        }
        where(&g_x.devs[J.d], loc, sizeof(loc));
        klog("usb: port %s disconnected\n", loc);
        g_x.disconnects++;
        J.i = g_x.devs[J.d].slot;
        dev_forget(J.d); /* nothing of it is used from here on */
        if (J.i) {
            AWAIT(wait_cmd(0, (TRB_DISABLE_SLOT << 10) | (J.i << 24)));
        }
    }
    /* Something is plugged in again already: look at it afresh. */
    if (J.j.kind == JOB_ROOT && (rd32(g_x.op, portsc_off(J.port)) & PORT_CCS)) {
        job_queue(JOB_ROOT, 0, J.port);
    } else if (J.j.kind == JOB_HUB && (J.status & HUB_PS_CONNECTION)) {
        job_queue(JOB_HUB, (u8)J.parent, J.port);
    }
    return 1;

enumerate:
    /* ---- a new device on J.parent/J.port at J.speed with J.route ---- */
    J.d = -1;
    for (int i = 0; i < MAX_DEVS; i++) {
        if (!g_x.devs[i].used) {
            J.d = i;
            break;
        }
    }
    if (J.d < 0) {
        klog("usb: too many devices\n");
        return 1;
    }
    d = &g_x.devs[J.d];
    tweak_memset(d, 0, sizeof(*d));
    d->used = 1;
    d->parent = J.parent;
    d->port = J.port;
    d->speed = J.speed;
    d->route = J.route;
    if (J.parent < 0) {
        d->root_port = J.port;
    } else {
        Dev *h = &g_x.devs[J.parent];
        d->root_port = h->root_port;
        d->depth = (u8)(h->depth + 1);
        /* Low/full speed behind a high-speed hub goes through its
         * transaction translator; deeper hubs inherit it. */
        if (h->speed == 3 && J.speed < 3) {
            d->tt_slot = h->slot;
            d->tt_port = J.port;
        } else {
            d->tt_slot = h->tt_slot;
            d->tt_port = h->tt_port;
        }
    }
    g_x.devices++;
    g_x.connects++;
    d->in = dma_page(&d->in_phys);
    d->out = dma_page(&d->out_phys);
    if (!d->in || !d->out || ring_init(&d->ep0) != 0) {
        goto fail;
    }
    AWAIT(wait_cmd(0, TRB_ENABLE_SLOT << 10));
    d = &g_x.devs[J.d];
    if (!ok() || J.ev_slot == 0 || J.ev_slot > g_x.max_slots || g_x.dcbaa[J.ev_slot]) {
        goto fail;
    }
    d->slot = (u8)J.ev_slot;
    g_x.dcbaa[d->slot] = d->out_phys;
    ctx(d->in, 0)[1] = 3u; /* add slot and EP0 */
    ctx(d->in, 1)[0] = d->route | ((u32)d->speed << 20) | (1u << 27);
    ctx(d->in, 1)[1] = (u32)d->root_port << 16;
    ctx(d->in, 1)[2] = d->tt_slot | ((u32)d->tt_port << 8);
    ctx(d->in, 2)[1] = (3u << 1) | (4u << 3) | (default_mps(d->speed) << 16); /* CErr 3, control */
    ctx(d->in, 2)[2] = (u32)d->ep0.phys | 1u;
    ctx(d->in, 2)[3] = (u32)(d->ep0.phys >> 32);
    ctx(d->in, 2)[4] = 8;
    AWAIT(wait_cmd(g_x.devs[J.d].in_phys, (TRB_ADDRESS << 10) | ((u32)g_x.devs[J.d].slot << 24)));
    if (!ok()) {
        goto fail;
    }
    AWAIT(wait_xfer(&g_x.devs[J.d], 0x80, 6, 0x0100, 0, 8)); /* GET_DESCRIPTOR(device), 8 bytes */
    if (!ok()) {
        goto fail;
    }
    d = &g_x.devs[J.d];
    J.k = d->speed >= 4 ? (1u << (g_x.xfer[7] & 15)) : g_x.xfer[7];
    if (J.k && J.k != default_mps(d->speed)) {
        /* full-speed devices may use 8..64: tell the controller */
        tweak_memset(d->in, 0, TWEAK_PAGE_SIZE);
        ctx(d->in, 0)[1] = 2u;
        ctx(d->in, 2)[1] = (3u << 1) | (4u << 3) | (J.k << 16);
        ctx(d->in, 2)[2] = (u32)d->ep0.phys | 1u;
        ctx(d->in, 2)[3] = (u32)(d->ep0.phys >> 32);
        ctx(d->in, 2)[4] = 8;
        AWAIT(wait_cmd(g_x.devs[J.d].in_phys, (TRB_EVALUATE << 10) | ((u32)g_x.devs[J.d].slot << 24)));
        if (!ok()) {
            goto fail;
        }
    }
    AWAIT(wait_xfer(&g_x.devs[J.d], 0x80, 6, 0x0100, 0, 18));
    if (!ok()) {
        goto fail;
    }
    J.vid = (u16)(g_x.xfer[8] | (g_x.xfer[9] << 8));
    J.pid = (u16)(g_x.xfer[10] | (g_x.xfer[11] << 8));
    AWAIT(wait_xfer(&g_x.devs[J.d], 0x80, 6, 0x0200, 0, 9)); /* configuration, header */
    J.total = (u32)g_x.xfer[2] | ((u32)g_x.xfer[3] << 8);
    if (!ok() || J.total < 9) {
        goto fail;
    }
    if (J.total > 1024) {
        J.total = 1024;
    }
    AWAIT(wait_xfer(&g_x.devs[J.d], 0x80, 6, 0x0200, 0, (u16)J.total));
    if (!ok()) {
        goto fail;
    }
    where(&g_x.devs[J.d], loc, sizeof(loc));
    J.nif = hid_parse_config(g_x.xfer, J.total, J.ifs, HID_MAX_IFACES);
    if (J.nif <= 0) {
        klog("usb: port %s %s-speed %04x:%04x, not a boot keyboard, mouse or hub\n", loc,
             speed_name(g_x.devs[J.d].speed), J.vid, J.pid);
        return 1; /* stays addressed and unused */
    }
    AWAIT(wait_xfer(&g_x.devs[J.d], 0x00, 9, J.ifs[0].config, 0, 0)); /* SET_CONFIGURATION */
    if (!ok()) {
        goto fail;
    }
    for (J.i = 0; J.i < (u32)J.nif; J.i++) {
        if (J.ifs[J.i].protocol == HID_PROTO_HUB) {
            /* ---- a hub: descriptor, hub slot context, status endpoint, power ---- */
            if (g_x.devs[J.d].speed >= 4) {
                where(&g_x.devs[J.d], loc, sizeof(loc));
                klog("usb: port %s: USB 3 hubs are not supported (its USB 2 half is)\n", loc);
                continue;
            }
            AWAIT(wait_xfer(&g_x.devs[J.d], 0xA0, 6, 0x2900, 0, 9)); /* GET_DESCRIPTOR(hub) */
            if (!ok() || usb_parse_hub(g_x.xfer, 9, &J.hub) != 0) {
                goto fail;
            }
            g_x.devs[J.d].hub_ports = J.hub.ports;
            J.k = (u32)open_endpoint(J.d, &J.ifs[J.i]);
            if ((int)J.k < 0) {
                goto fail;
            }
            AWAIT(wait_cmd(g_x.devs[J.d].in_phys, (TRB_CONFIG_EP << 10) | ((u32)g_x.devs[J.d].slot << 24)));
            if (!ok()) {
                goto fail;
            }
            start_reads(&g_x.eps[J.k]);
            where(&g_x.devs[J.d], loc, sizeof(loc));
            klog("usb: port %s %s-speed %04x:%04x hub with %u ports\n", loc, speed_name(g_x.devs[J.d].speed),
                 J.vid, J.pid, J.hub.ports);
            for (J.k = 1; J.k <= J.hub.ports; J.k++) {
                AWAIT(wait_xfer(&g_x.devs[J.d], 0x23, 3, HUB_PORT_POWER, (u16)J.k, 0)); /* SET_FEATURE */
            }
            AWAIT(wait_ticks((J.hub.power_good * 2u + 9) / 10 + 1));
            /* Look at every port once; later changes come from the endpoint. */
            for (J.k = 1; J.k <= J.hub.ports; J.k++) {
                job_queue(JOB_HUB, (u8)J.d, (u8)J.k);
            }
            continue;
        }
        /* ---- a boot keyboard or mouse ---- */
        AWAIT(wait_xfer(&g_x.devs[J.d], 0x21, 0x0B, 0, J.ifs[J.i].iface, 0)); /* SET_PROTOCOL(boot) */
        if (J.cc == (int)CC_STALL) {
            goto unstall;
        }
        if (J.ifs[J.i].protocol == HID_PROTO_KEYBOARD) {
            AWAIT(wait_xfer(&g_x.devs[J.d], 0x21, 0x0A, 0, J.ifs[J.i].iface, 0)); /* SET_IDLE: changes only */
            if (J.cc == (int)CC_STALL) {
                /* Optional for devices: a refusal halts EP0, which must be
                 * reset and pointed past the refused transfer. */
            unstall:
                AWAIT(wait_cmd(0, (TRB_RESET_EP << 10) | (1u << 16) | ((u32)g_x.devs[J.d].slot << 24)));
                AWAIT(wait_cmd((g_x.devs[J.d].ep0.phys + (u64)g_x.devs[J.d].ep0.enq * sizeof(Trb)) |
                                   g_x.devs[J.d].ep0.cycle,
                               (TRB_SET_DEQ << 10) | (1u << 16) | ((u32)g_x.devs[J.d].slot << 24)));
                if (!ok()) {
                    goto fail;
                }
            }
        }
        J.k = (u32)open_endpoint(J.d, &J.ifs[J.i]);
        if ((int)J.k < 0) {
            continue;
        }
        AWAIT(wait_cmd(g_x.devs[J.d].in_phys, (TRB_CONFIG_EP << 10) | ((u32)g_x.devs[J.d].slot << 24)));
        if (!ok()) {
            ep_close(&g_x.eps[J.k]);
            continue;
        }
        start_reads(&g_x.eps[J.k]);
        where(&g_x.devs[J.d], loc, sizeof(loc));
        klog("usb: port %s %s-speed %04x:%04x %s ep %x mps %u interval %u\n", loc, speed_name(g_x.devs[J.d].speed),
             J.vid, J.pid, J.ifs[J.i].protocol == HID_PROTO_KEYBOARD ? "keyboard" : "mouse", J.ifs[J.i].ep,
             J.ifs[J.i].max_packet, J.ifs[J.i].interval);
    }
    return 1;

fail:
    where(&g_x.devs[J.d], loc, sizeof(loc));
    klog("usb: port %s: setup failed (completion %d)\n", loc, J.cc);
    J.i = g_x.devs[J.d].slot;
    dev_forget(J.d);
    if (J.i) {
        AWAIT(wait_cmd(0, (TRB_DISABLE_SLOT << 10) | (J.i << 24)));
    }
    return 1;
    END;
    return 1;
}

/* Starts or continues jobs while they make progress without waiting. */
static void jobs_step(void) {
    for (int guard = 0; guard < 32; guard++) {
        if (J.active) {
            if (J.op == OP_DELAY && timer_ticks() >= J.deadline) {
                J.op = OP_NONE;
            } else if ((J.op == OP_CMD || J.op == OP_XFER) && timer_ticks() >= J.deadline) {
                J.op = OP_NONE;
                J.cc = -1; /* timed out */
            }
            if (J.op != OP_NONE) {
                return;
            }
            if (!job_run()) {
                continue;
            }
            J.active = 0;
        }
        if (g_x.qcount == 0) {
            return;
        }
        Job next = g_x.queue[g_x.qhead];
        g_x.qhead = (g_x.qhead + 1) % JOB_QUEUE;
        g_x.qcount--;
        tweak_memset(&J, 0, sizeof(J));
        J.active = 1;
        J.j = next;
    }
}

/* ---------------------------------------------------------- events */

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

static void report(Endpoint *ep, const Trb *e) {
    u64 ptr = e->param;
    u32 cc = e->status >> 24;
    if (ptr < ep->ring.phys || ptr >= ep->ring.phys + (RING_TRBS - 1) * sizeof(Trb) || (ptr & 15)) {
        return;
    }
    const Trb *done = &ep->ring.t[(ptr - ep->ring.phys) / sizeof(Trb)];
    u64 buf = done->param;
    if (buf < ep->buf_phys || buf >= ep->buf_phys + EP_INFLIGHT * REPORT_SLOT) {
        return;
    }
    if (cc != CC_SUCCESS && cc != CC_SHORT) {
        klog("usb: endpoint %u of slot %u stopped (completion %u)\n", ep->dci, ep->slot, cc);
        ep->dead = 1;
        return;
    }
    u32 residual = e->status & 0xFFFFFF;
    u32 len = residual < ep->mps ? ep->mps - residual : 0;
    const u8 *r = ep->buf + (buf - ep->buf_phys);
    if (!ep->seen && len) {
        ep->seen = 1;
        char loc[24];
        where(&g_x.devs[ep->dev], loc, sizeof(loc));
        klog("usb: port %s first %s report\n", loc,
             ep->protocol == HID_PROTO_KEYBOARD ? "keyboard" : ep->protocol == HID_PROTO_MOUSE ? "mouse" : "hub");
    }
    if (ep->protocol == HID_PROTO_KEYBOARD) {
        hid_keyboard_report(&ep->kbd, r, len);
    } else if (ep->protocol == HID_PROTO_MOUSE) {
        hid_mouse_report(r, len);
    } else {
        /* hub status change bitmap: bit n = port n */
        u32 ports = g_x.devs[ep->dev].hub_ports;
        for (u32 p = 1; p <= ports && p / 8 < len; p++) {
            if (r[p / 8] & (1u << (p % 8))) {
                job_queue(JOB_HUB, (u8)ep->dev, (u8)p);
            }
        }
    }
    ring_push(&ep->ring, buf, ep->mps, (TRB_NORMAL << 10) | TRB_IOC | TRB_ISP);
    doorbell(ep->slot, ep->dci);
}

static Endpoint *endpoint_of(u32 slot, u32 dci) {
    for (u32 i = 0; i < MAX_EPS; i++) {
        if (g_x.eps[i].used && !g_x.eps[i].dead && g_x.eps[i].slot == slot && g_x.eps[i].dci == dci) {
            return &g_x.eps[i];
        }
    }
    return 0;
}

static void event(const Trb *e) {
    u32 type = (e->control >> 10) & 0x3F;
    u32 cc = e->status >> 24;
    u32 slot = e->control >> 24;
    if (type == TRB_EV_PORT) {
        u32 port = (u32)(e->param >> 24) & 0xFF;
        if (port >= 1 && port <= g_x.ports) {
            job_queue(JOB_ROOT, 0, (u8)port);
        }
        return;
    }
    if (type == TRB_EV_COMMAND) {
        if (J.active && J.op == OP_CMD && e->param == J.trb) {
            J.cc = (int)cc;
            J.ev_slot = slot;
            J.op = OP_NONE;
        }
        return;
    }
    if (type != TRB_EV_TRANSFER) {
        return;
    }
    u32 dci = (e->control >> 16) & 0x1F;
    if (dci == 1) {
        /* EP0: the end of the job's control transfer (success on the status
         * stage, or an error on any stage). */
        if (J.active && J.op == OP_XFER && slot == J.slot && (e->param == J.trb || cc != CC_SUCCESS)) {
            J.cc = (int)cc;
            J.op = OP_NONE;
        }
        return;
    }
    Endpoint *ep = endpoint_of(slot, dci);
    if (ep) {
        report(ep, e);
    }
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
        event(e);
    }
    if (any) {
        wr64(g_x.rt, IR_ERDP, (g_x.ev_phys + (u64)g_x.ev_deq * sizeof(Trb)) | 8u); /* EHB */
    }
    jobs_step();
}

/* -------------------------------------------------------- bring-up */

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
    g_x.max_slots = (hcs1 & 0xFF) < 32 ? (hcs1 & 0xFF) : 32;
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
        u32 sc = rd32(g_x.op, portsc_off(p));
        if (!(sc & PORT_PP)) {
            wr32(g_x.op, portsc_off(p), (sc & PORT_KEEP) | PORT_PP);
        }
    }
    delay_ticks(10);
    for (int i = 0; i < MAX_DEVS; i++) {
        g_x.devs[i].parent = -1;
    }
    /* Every port gets a look (connected or not); the tick does the rest. */
    for (u32 p = 1; p <= g_x.ports; p++) {
        job_queue(JOB_ROOT, 0, (u8)p);
    }
    return 0;
}

static PciFunc g_found;

static int find_xhci(const PciFunc *f, void *ctx) {
    (void)ctx;
    if (f->class_code == 0x0C && f->subclass == 0x03 && f->prog_if == 0x30) {
        g_found = *f;
        return 1;
    }
    return 0;
}

u32 xhci_init(void) {
    tweak_memset(&g_x, 0, sizeof(g_x));
    tweak_memset(&J, 0, sizeof(J));
    tweak_memset(&g_found, 0, sizeof(g_found));
    pci_scan(find_xhci, 0);
    if (!g_found.vendor) {
        klog("xhci: none\n");
        return 0;
    }
    if (setup(&g_found) != 0) {
        return 0;
    }
    g_x.ready = 1;
    return 1;
}

void xhci_counts(u32 *devices, u32 *keyboards, u32 *mice, u32 *hubs) {
    *devices = g_x.devices;
    *keyboards = g_x.keyboards;
    *mice = g_x.mice;
    *hubs = g_x.hubs;
}

void xhci_settle(u64 max_ticks) {
    u64 deadline = timer_ticks() + max_ticks;
    while ((J.active || g_x.qcount) && timer_ticks() < deadline) {
        arch_pause();
    }
    klog("usb: devices=%u keyboards=%u mice=%u hubs=%u\n", g_x.devices, g_x.keyboards, g_x.mice, g_x.hubs);
}

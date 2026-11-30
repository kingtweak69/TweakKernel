#include "kernel/platform/pc/ps2.h"

#include "kernel/platform/pc/pic.h"
#include "tweak/arch.h"
#include "tweak/console.h"
#include "tweak/input.h"

#define DATA 0x60
#define STATUS 0x64
#define CMD 0x64

static int g_present;
static u32 g_irqs, g_bytes;
static int g_led_pending = -1; /* the LED byte to send after the keyboard ACKs 0xED */

/* 0.20.0: the PS/2 mouse on the controller's second port, the pointer of
 * virtual machines' VNC consoles (and of older PCs). 3-byte packets, or 4
 * with an IntelliMouse wheel. */
static int g_mouse;           /* 0 none, 3 or 4: packet size */
static u8 g_pkt[4];
static u32 g_pkt_len;

/* 0.20.2: vmmouse, the absolute pointer of QEMU "pc" machines (VMware's
 * backdoor port; on by default, and how a KVM VPS's VNC console sends
 * where the cursor is, when the VM has no USB tablet). Once switched to
 * absolute, QEMU sends positions through the backdoor and only nudges the
 * PS/2 mouse (a 1-count packet) so its interrupt fires. Probed only under
 * a hypervisor. */
#define VMPORT 0x5658
#define VMPORT_MAGIC 0x564D5868u
#define VM_GETVERSION 10u
#define VM_ABS_DATA 39u
#define VM_ABS_STATUS 40u
#define VM_ABS_COMMAND 41u
#define VM_CMD_READ_ID 0x45414552u
#define VM_CMD_DISABLE 0x000000F5u
#define VM_CMD_ABSOLUTE 0x53424152u
#define VM_ID 0x3442554Au
static int g_vmmouse;

static void vmport(u32 cmd, u32 arg, u32 out[4]) {
    u32 a = VMPORT_MAGIC, b = arg, c = cmd, d = VMPORT;
    __asm__ volatile("inl %%dx, %%eax" : "+a"(a), "+b"(b), "+c"(c), "+d"(d)::"memory");
    out[0] = a, out[1] = b, out[2] = c, out[3] = d;
}

static int under_hypervisor(void) {
    u32 a = 1, b, c = 0, d;
    __asm__ volatile("cpuid" : "+a"(a), "=b"(b), "+c"(c), "=d"(d));
    return (c >> 31) & 1;
}

static int vmmouse_init(void) {
    u32 r[4];
    if (!under_hypervisor()) {
        return 0;
    }
    vmport(VM_GETVERSION, 0, r);
    if (r[1] != VMPORT_MAGIC || r[0] == 0xFFFFFFFFu) {
        return 0;
    }
    vmport(VM_ABS_COMMAND, VM_CMD_READ_ID, r);
    vmport(VM_ABS_STATUS, 0, r);
    if ((r[0] & 0xFFFF) == 0 || (r[0] & 0xFFFF0000u) == 0xFFFF0000u) {
        return 0;
    }
    vmport(VM_ABS_DATA, 1, r);
    if (r[0] != VM_ID) {
        klog("ps2: vmmouse answered %x, not its id\n", r[0]);
        return 0;
    }
    vmport(VM_ABS_COMMAND, VM_CMD_ABSOLUTE, r);
    klog("ps2: vmmouse: absolute pointer\n");
    return 1;
}

/* Positions the backdoor holds: 4 words each (buttons, x, y, wheel). */
static void vmmouse_drain(void) {
    for (int i = 0; g_vmmouse && i < 32; i++) {
        u32 r[4];
        vmport(VM_ABS_STATUS, 0, r);
        if ((r[0] & 0xFFFF0000u) == 0xFFFF0000u) {
            klog("ps2: vmmouse error; back to the plain mouse\n");
            vmport(VM_ABS_COMMAND, VM_CMD_DISABLE, r);
            g_vmmouse = 0;
            return;
        }
        if ((r[0] & 0xFFFF) < 4) {
            return;
        }
        vmport(VM_ABS_DATA, 4, r);
        const u8 buttons = (u8)(((r[0] & 0x20) ? TWEAK_BUTTON_LEFT : 0) | ((r[0] & 0x10) ? TWEAK_BUTTON_RIGHT : 0) |
                                ((r[0] & 0x08) ? TWEAK_BUTTON_MIDDLE : 0));
        const i32 wheel = -(i32)(i8)(u8)r[3]; /* its z: positive is toward the user */
        if (r[0] & 0x00010000u) { /* a relative packet */
            input_pointer((i32)r[1], (i32)r[2], wheel, buttons);
        } else {
            input_pointer_abs((r[1] & 0xFFFF) * TWEAK_POINTER_ABS_MAX / 0xFFFF,
                              (r[2] & 0xFFFF) * TWEAK_POINTER_ABS_MAX / 0xFFFF, wheel, buttons);
        }
    }
}

static void mouse_byte(u8 b) {
    if (!g_mouse) {
        return;
    }
    if (g_pkt_len == 0 && (b & 0x08) == 0) {
        return; /* not a first byte: resynchronise */
    }
    g_pkt[g_pkt_len++] = b;
    if (g_pkt_len < (u32)g_mouse) {
        return;
    }
    g_pkt_len = 0;
    u8 f = g_pkt[0];
    if (f & 0xC0) {
        return; /* overflow: the motion is meaningless */
    }
    i32 dx = (i32)g_pkt[1] - ((f & 0x10) ? 256 : 0);
    i32 dy = (i32)g_pkt[2] - ((f & 0x20) ? 256 : 0);
    i32 wheel = 0;
    if (g_mouse == 4) {
        i32 z = g_pkt[3] & 0x0F;
        if (z & 0x08) {
            z -= 16;
        }
        wheel = -z; /* PS/2: negative is up; ours: positive is up */
    }
    static int seen;
    if (!seen) {
        seen = 1;
        klog("ps2: first mouse packet\n");
    }
    if (g_vmmouse) {
        vmmouse_drain();
        if (dx == 1 && dy == 0 && wheel == 0 && (f & 7) == 0) {
            return; /* vmmouse's nudge, not motion */
        }
    }
    /* PS/2 counts y upwards; the pointer queue counts it downwards. */
    input_pointer(dx, -dy, wheel, (u8)(f & 7));
}

/* Reads what the controller holds. From IRQ 1, and from every timer tick
 * too: on some laptops the keyboard controller's interrupt never reaches
 * the legacy PIC, and polling still gets the keys. */
static void drain(void) {
    for (int i = 0; i < 16 && (arch_inb(STATUS) & 1); i++) {
        u8 st = arch_inb(STATUS);
        u8 b = arch_inb(DATA);
        g_bytes++;
        if (st & 0x20) {
            mouse_byte(b); /* auxiliary (mouse) byte */
            continue;
        }
        if (b == 0xFA && g_led_pending >= 0) {
            /* ACK of SET LEDS: now the light bits. */
            arch_outb(DATA, (u8)g_led_pending);
            g_led_pending = -1;
            continue;
        }
        int pressed = 0;
        u16 usage = ps2_decode(b, &pressed);
        if (usage) {
            static int seen;
            if (!seen) {
                seen = 1;
                klog("ps2: first key\n");
            }
            input_key(usage, pressed);
        }
    }
}

static void ps2_irq(u8 vector) {
    (void)vector;
    g_irqs++;
    drain();
    pic_eoi(1);
}

static void ps2_mouse_irq(u8 vector) {
    (void)vector;
    g_irqs++;
    drain();
    pic_eoi(12);
}

void ps2_poll(void) {
    if (g_present) {
        drain();
        vmmouse_drain(); /* a nudge can be lost; positions never are */
    }
}

void ps2_counters(u32 *present, u32 *irqs, u32 *bytes) {
    *present = (u32)g_present;
    *irqs = g_irqs;
    *bytes = g_bytes;
}

/* Keyboard lights: bit 0 scroll, 1 num, 2 caps. Sent as 0xED, then (after
 * the keyboard's ACK, in drain) the bits. Never blocks: called from key
 * handling. */
static void set_leds(u8 locks) {
    if (!g_present || (arch_inb(STATUS) & 2)) {
        return;
    }
    g_led_pending = ((locks & TWEAK_MOD_NUM) ? 2 : 0) | ((locks & TWEAK_MOD_CAPS) ? 4 : 0);
    arch_outb(DATA, 0xED);
}

static int wait_write(void) {
    for (u32 i = 0; i < 1000000; i++) {
        if ((arch_inb(STATUS) & 2) == 0) {
            return 0;
        }
        arch_pause();
    }
    return -1;
}

static int wait_read(void) {
    for (u32 i = 0; i < 1000000; i++) {
        if (arch_inb(STATUS) & 1) {
            return 0;
        }
        arch_pause();
    }
    return -1;
}

/* A byte to the mouse; returns its reply (0xFA ACK), or -1. */
static int aux_send(u8 b) {
    if (wait_write()) {
        return -1;
    }
    arch_outb(CMD, 0xD4);
    if (wait_write()) {
        return -1;
    }
    arch_outb(DATA, b);
    if (wait_read()) {
        return -1;
    }
    return arch_inb(DATA);
}

static int aux_read(void) {
    if (wait_read()) {
        return -1;
    }
    return arch_inb(DATA);
}

/* Resets the mouse to its defaults, asks for the wheel (the IntelliMouse
 * knock: sample rates 200, 100, 80, then ID 3), and starts streaming. */
static int mouse_init(void) {
    if (aux_send(0xF6) != 0xFA) {
        return -1;
    }
    static const u8 knock[] = {200, 100, 80};
    for (u32 i = 0; i < 3; i++) {
        if (aux_send(0xF3) != 0xFA || aux_send(knock[i]) != 0xFA) {
            return -1;
        }
    }
    int size = 3;
    if (aux_send(0xF2) == 0xFA && aux_read() == 3) {
        size = 4;
    }
    if (aux_send(0xF3) != 0xFA || aux_send(100) != 0xFA) { /* 100 reports a second */
        return -1;
    }
    if (aux_send(0xF4) != 0xFA) {
        return -1;
    }
    return size;
}

int ps2_init(void) {
    if (arch_inb(STATUS) == 0xFF) {
        return -1; /* no controller */
    }
    if (wait_write()) {
        return -1;
    }
    arch_outb(CMD, 0xAD); /* disable port 1 */
    wait_write();
    arch_outb(CMD, 0xA7); /* disable port 2 */
    for (int i = 0; i < 64 && (arch_inb(STATUS) & 1); i++) {
        (void)arch_inb(DATA);
    }
    wait_write();
    arch_outb(CMD, 0x20);
    if (wait_read()) {
        return -1;
    }
    u8 cfg = arch_inb(DATA);
    cfg |= 0x01;           /* port 1 interrupt */
    cfg |= 0x40;           /* translate to set 1 */
    cfg &= (u8)~0x12;      /* port 1 clock on, port 2 interrupt off (for now) */
    wait_write();
    arch_outb(CMD, 0x60);
    wait_write();
    arch_outb(DATA, cfg);
    wait_write();
    arch_outb(CMD, 0xAE); /* enable port 1 */
    wait_write();
    arch_outb(DATA, 0xF4); /* keyboard: enable scanning */
    if (wait_read() == 0) {
        (void)arch_inb(DATA); /* ACK */
    }
    /* The mouse port, when the controller has one. */
    wait_write();
    arch_outb(CMD, 0xA8); /* enable port 2 */
    int msize = mouse_init();
    if (msize > 0) {
        cfg |= 0x02;          /* port 2 interrupt */
        cfg &= (u8)~0x20;     /* port 2 clock on */
        wait_write();
        arch_outb(CMD, 0x60);
        wait_write();
        arch_outb(DATA, cfg);
        arch_irq_install(44, ps2_mouse_irq);
        arch_outb(0xA1, (u8)(arch_inb(0xA1) & ~0x10)); /* slave PIC: IRQ 12 */
        arch_outb(0x21, (u8)(arch_inb(0x21) & ~0x04)); /* master: the cascade */
        g_mouse = msize;
        klog("ps2: mouse on irq12, %s\n", msize == 4 ? "wheel" : "no wheel");
        g_vmmouse = vmmouse_init();
    } else {
        wait_write();
        arch_outb(CMD, 0xA7); /* no mouse: port 2 off again */
    }
    for (int i = 0; i < 16 && (arch_inb(STATUS) & 1); i++) {
        (void)arch_inb(DATA); /* stray replies */
    }
    arch_irq_install(33, ps2_irq);
    u8 mask = arch_inb(0x21);
    arch_outb(0x21, (u8)(mask & ~0x02));
    g_present = 1;
    input_set_led_hook(set_leds);
    set_leds(input_locks()); /* the firmware may have left Num Lock lit */
    klog("ps2: keyboard on irq1 cfg=%x (also polled)\n", cfg);
    return 0;
}

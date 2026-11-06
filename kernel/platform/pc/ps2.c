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

/* Reads what the controller holds. From IRQ 1, and from every timer tick
 * too: on some laptops the keyboard controller's interrupt never reaches
 * the legacy PIC, and polling still gets the keys. */
static void drain(void) {
    for (int i = 0; i < 16 && (arch_inb(STATUS) & 1); i++) {
        u8 st = arch_inb(STATUS);
        u8 b = arch_inb(DATA);
        g_bytes++;
        if (st & 0x20) {
            continue; /* auxiliary (mouse) byte */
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

void ps2_poll(void) {
    if (g_present) {
        drain();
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
    cfg &= (u8)~0x12;      /* port 1 clock on, port 2 interrupt off */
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
    arch_irq_install(33, ps2_irq);
    u8 mask = arch_inb(0x21);
    arch_outb(0x21, (u8)(mask & ~0x02));
    g_present = 1;
    input_set_led_hook(set_leds);
    set_leds(input_locks()); /* the firmware may have left Num Lock lit */
    klog("ps2: keyboard on irq1 cfg=%x (also polled)\n", cfg);
    return 0;
}

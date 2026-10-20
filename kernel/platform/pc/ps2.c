#include "kernel/platform/pc/ps2.h"
#include "kernel/platform/pc/pic.h"
#include "tweak/arch.h"
#include "tweak/console.h"
#include "tweak/dev.h"

/* 8042 PS/2 controller, first port only. The controller's scancode
 * translation stays on, so the stream is set 1 whatever the keyboard speaks.
 * Bytes go to input_push untouched; decoding is the reader's job. */

#define PS2_DATA 0x60
#define PS2_STATUS 0x64
#define PS2_CMD 0x64

#define ST_OUT_FULL 0x01
#define ST_IN_FULL 0x02
#define ST_AUX 0x20

#define CFG_IRQ1 0x01
#define CFG_IRQ12 0x02
#define CFG_PORT1_CLOCK_OFF 0x10
#define CFG_TRANSLATE 0x40

static int wait_write(void) {
    for (u32 i = 0; i < 100000; i++) {
        if ((arch_inb(PS2_STATUS) & ST_IN_FULL) == 0) {
            return 0;
        }
        arch_pause();
    }
    return -1;
}

static int wait_read(void) {
    for (u32 i = 0; i < 100000; i++) {
        if (arch_inb(PS2_STATUS) & ST_OUT_FULL) {
            return 0;
        }
        arch_pause();
    }
    return -1;
}

static int command(u8 cmd) {
    if (wait_write()) {
        return -1;
    }
    arch_outb(PS2_CMD, cmd);
    return 0;
}

static void flush(void) {
    for (u32 i = 0; i < 64 && (arch_inb(PS2_STATUS) & ST_OUT_FULL); i++) {
        (void)arch_inb(PS2_DATA);
    }
}

static void ps2_irq(u8 vector) {
    (void)vector;
    /* Drain everything the controller holds; mouse bytes are not ours. */
    for (u32 i = 0; i < 16; i++) {
        u8 st = arch_inb(PS2_STATUS);
        if ((st & ST_OUT_FULL) == 0) {
            break;
        }
        u8 code = arch_inb(PS2_DATA);
        if ((st & ST_AUX) == 0) {
            input_push(code);
        }
    }
    pic_eoi(1);
}

int ps2_init(void) {
    /* No controller: the status port floats high. */
    if (arch_inb(PS2_STATUS) == 0xFF) {
        klog("ps2: no controller\n");
        return -1;
    }
    if (command(0xAD) || command(0xA7)) { /* disable both ports */
        klog("ps2: controller not responding\n");
        return -1;
    }
    flush();
    if (command(0x20) || wait_read()) {
        klog("ps2: cannot read config\n");
        return -1;
    }
    u8 cfg = arch_inb(PS2_DATA);
    cfg |= CFG_IRQ1 | CFG_TRANSLATE;
    cfg &= (u8)~(CFG_IRQ12 | CFG_PORT1_CLOCK_OFF);
    if (command(0x60) || wait_write()) {
        return -1;
    }
    arch_outb(PS2_DATA, cfg);
    arch_irq_install(33, ps2_irq);
    if (command(0xAE)) { /* enable port 1 */
        return -1;
    }
    flush();
    u8 mask = arch_inb(0x21);
    arch_outb(0x21, (u8)(mask & ~0x02));
    klog("ps2: keyboard on irq1 cfg=%x\n", (unsigned)cfg);
    return 0;
}
